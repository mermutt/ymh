#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "test_support.hpp"

#include "ymh/agent/agent_registry.hpp"
#include "ymh/agent/watch_service.hpp"
#include "ymh/agent/workspace_runtime.hpp"
#include "ymh/config/config.hpp"
#include "ymh/llm/fake_llm.hpp"
#include "ymh/policy/permission_policy.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/session/session_manager.hpp"

namespace {

using namespace ymh;
namespace fs = std::filesystem;

std::string config_text(bool allow_shell) {
    std::string text = R"({
  "llm": { "provider": "fake", "model": "fake-model", "api_key": "test" },
  "permissions": { "default": "ask", "read": "allow", "write": "ask", "shell": "ask" }
})";
    if (allow_shell) {
        text = R"({
  "llm": { "provider": "fake", "model": "fake-model", "api_key": "test" },
  "permissions": {
    "default": "ask", "read": "allow", "write": "ask", "shell": "ask",
    "rules": [ { "tool": "shell", "effect": "allow", "id": "shell.allow" } ]
  }
})";
    }
    return text;
}

void write_config(const fs::path& path, const std::string& text) {
    {
        std::ofstream stream{path, std::ios::binary | std::ios::trunc};
        ASSERT_TRUE(stream.good());
        stream << text;
        ASSERT_TRUE(stream.good());
    }
    // `llm.api_key` may only live in a private file.
    std::error_code error;
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, error);
    ASSERT_FALSE(error);
}

PermissionRequest outside_shell(const fs::path& root) {
    PermissionRequest request;
    request.tool      = "shell";
    request.root      = root;
    request.roots     = {root};
    request.arguments = nlohmann::json{{"command", "cat /elsewhere/file.txt"}};
    request.sandbox   = SandboxMode::WorkspaceWrite;
    return request;
}

class ScopedHome {
public:
    explicit ScopedHome(const fs::path& value) {
        if (const char* previous = std::getenv("HOME"); previous != nullptr) {
            previous_ = previous;
        }
        ::setenv("HOME", value.c_str(), 1);
    }

    ~ScopedHome() {
        if (previous_.has_value()) {
            ::setenv("HOME", previous_->c_str(), 1);
        } else {
            ::unsetenv("HOME");
        }
    }

    ScopedHome(const ScopedHome&)            = delete;
    ScopedHome& operator=(const ScopedHome&) = delete;

private:
    std::optional<std::string> previous_;
};

class ScopedHostKey {
public:
    explicit ScopedHostKey(std::string value) {
        if (const char* previous = std::getenv("YMH_HOST_KEY"); previous != nullptr) {
            previous_ = previous;
        }
        ::setenv("YMH_HOST_KEY", value.c_str(), 1);
    }

    ~ScopedHostKey() {
        if (previous_.has_value()) {
            ::setenv("YMH_HOST_KEY", previous_->c_str(), 1);
        } else {
            ::unsetenv("YMH_HOST_KEY");
        }
    }

    ScopedHostKey(const ScopedHostKey&)            = delete;
    ScopedHostKey& operator=(const ScopedHostKey&) = delete;

private:
    std::optional<std::string> previous_;
};

struct RuntimeFixture {
    ymh_test::TempWorkspace workspace;
    fs::path                config_dir;
    fs::path                config_path;

    RuntimeFixture() {
        config_dir = workspace.root / "config";
        fs::create_directories(config_dir);
        config_path = config_dir / "config.jsonc";
        write_config(config_path, config_text(false));
        fs::create_directories(workspace.root / ".ymh");
    }

    std::unique_ptr<WorkspaceRuntime> create(bool global_store = false) {
        return create_at(workspace.root, global_store);
    }

    std::unique_ptr<WorkspaceRuntime> create_at(const fs::path& root, bool global_store) {
        ConfigPaths paths;
        paths.global    = config_path;
        paths.workspace = workspace_config_path(root);

        WorkspaceRuntimeOptions options;
        options.config      = load_config(paths);
        options.root        = root;
        options.config_path = config_path;
        options.boot_id     = BootId{"test-boot"};
        // The supervisor host attaches a resolver; watches only resume when it
        // is present, so mirror that here.
        options.attach_permission_resolver = true;
        options.use_global_session_store    = global_store;
        options.provider_factory = [](const LLMProviderConfig&) -> std::unique_ptr<LLMProvider> {
            return std::make_unique<FakeLLM>(FakeScript{});
        };
        auto created = WorkspaceRuntime::create(std::move(options));
        EXPECT_TRUE(created.has_value());
        return created.has_value() ? std::move(*created) : nullptr;
    }
};

TEST(WorkspaceRuntimeReload, PermissionEditAppliesWithoutRestart) {
    RuntimeFixture fixture;
    std::unique_ptr<WorkspaceRuntime> runtime = fixture.create();
    ASSERT_NE(runtime, nullptr);

    const PermissionRequest request = outside_shell(fixture.workspace.root);
    ASSERT_EQ(runtime->policy().evaluate(request), PolicyVerdict::Ask);

    write_config(fixture.config_path, config_text(true));
    EXPECT_TRUE(runtime->reload_permissions());
    EXPECT_EQ(runtime->policy().evaluate(request), PolicyVerdict::Allow);

    // Unchanged files are a no-op.
    EXPECT_FALSE(runtime->reload_permissions());
}

TEST(WorkspaceRuntimeReload, ReportsOnlyDedicatedWatchMonitorsAsInternal) {
    RuntimeFixture fixture;

    WatchSpec dedicated;
    dedicated.parent  = SessionId{"11111111-1111-4111-8111-111111111111"};
    dedicated.session = SessionId{"22222222-2222-4222-8222-222222222222"};
    dedicated.every   = std::chrono::seconds{60};
    dedicated.prompt  = "check";
    WatchSpec in_session;
    in_session.parent  = SessionId{"33333333-3333-4333-8333-333333333333"};
    in_session.session = in_session.parent;
    in_session.every   = std::chrono::seconds{60};
    in_session.prompt  = "check";
    {
        std::ofstream stream{workspace_watch_state_path(fixture.workspace.root),
                             std::ios::binary | std::ios::trunc};
        ASSERT_TRUE(stream.good());
        stream << serialize_watch_state({dedicated, in_session});
        ASSERT_TRUE(stream.good());
    }

    std::unique_ptr<WorkspaceRuntime> runtime = fixture.create();
    ASSERT_NE(runtime, nullptr);
    const std::vector<SessionId> monitors = runtime->watch_monitor_sessions();
    ASSERT_EQ(monitors.size(), 1U);
    EXPECT_EQ(monitors.front(), dedicated.session);
}

TEST(WorkspaceRuntimeReload, WatchResumeAcquiresTheSessionLease) {
    RuntimeFixture fixture;
    SessionId      session;
    {
        std::unique_ptr<WorkspaceRuntime> runtime = fixture.create();
        ASSERT_NE(runtime, nullptr);
        SessionOptions options;
        options.cwd   = fixture.workspace.root;
        options.model = "fake-model";
        options.title = "watch";
        session       = runtime->sessions().createSession(options);
    }

    WatchSpec watch;
    watch.parent  = SessionId{"11111111-1111-4111-8111-111111111111"};
    watch.session = session;
    watch.every   = std::chrono::seconds{60};
    watch.prompt  = "check";
    {
        std::ofstream stream{workspace_watch_state_path(fixture.workspace.root),
                             std::ios::binary | std::ios::trunc};
        ASSERT_TRUE(stream.good());
        stream << serialize_watch_state({watch});
        ASSERT_TRUE(stream.good());
    }

    std::unique_ptr<WorkspaceRuntime> runtime = fixture.create();
    ASSERT_NE(runtime, nullptr);
    EXPECT_FALSE(runtime->store().isLeaseHolder(session));

    runtime->resume_watches();
    EXPECT_TRUE(runtime->store().isLeaseHolder(session));
    EXPECT_NE(runtime->agents().findShared(session), nullptr);
}

TEST(WorkspaceRuntimeReload, GlobalStoreWritesSessionsUnderHome) {
    RuntimeFixture fixture;
    const fs::path home = fixture.workspace.root / "home";
    fs::create_directories(home);
    const char* previous = std::getenv("HOME");
    const std::string previous_home = previous == nullptr ? std::string{} : previous;
    ::setenv("HOME", home.c_str(), 1);

    SessionId session;
    {
        std::unique_ptr<WorkspaceRuntime> runtime = fixture.create(true);
        ASSERT_NE(runtime, nullptr);
        SessionOptions options;
        options.cwd   = fixture.workspace.root;
        options.model = "fake-model";
        options.title = "global";
        session       = runtime->sessions().createSession(options);
    }

    const ProjectRecord project = resolve_project(fixture.workspace.root, "global");
    EXPECT_TRUE(fs::is_regular_file(project_sessions_root(project.id) / session.value /
                                    "events.jsonl"));
    EXPECT_FALSE(fs::exists(fixture.workspace.root / ".ymh" / "sessions" / session.value));

    if (previous_home.empty()) {
        ::unsetenv("HOME");
    } else {
        ::setenv("HOME", previous_home.c_str(), 1);
    }
}

TEST(WorkspaceRuntimeReload, HomeRootUsesTheGlobalStoreInsideIt) {
    RuntimeFixture fixture;
    const fs::path home = fixture.workspace.root / "home";
    fs::create_directories(home);
    ScopedHome scoped_home(home);

    SessionId session;
    {
        std::unique_ptr<WorkspaceRuntime> runtime = fixture.create_at(home, true);
        ASSERT_NE(runtime, nullptr);
        SessionOptions options;
        options.cwd   = home;
        options.model = "fake-model";
        options.title = "home";
        session       = runtime->sessions().createSession(options);
    }

    const ProjectRecord project = resolve_project(home, "home");
    EXPECT_TRUE(fs::is_regular_file(project_sessions_root(project.id) / session.value /
                                    "events.jsonl"));
    EXPECT_TRUE(fs::is_regular_file(project_pointer_path(home)));
    // `$HOME/.ymh` is the global store, never the legacy per-workspace store.
    EXPECT_FALSE(fs::exists(home / ".ymh" / "sessions" / session.value));
}

TEST(WorkspaceRuntimeReload, SharedHomeSupportsTwoHosts) {
    RuntimeFixture fixture;
    const fs::path shared = fixture.workspace.root / "shared-home";
    fs::create_directories(shared);
    ScopedHome scoped_home(shared);

    ProjectRecord host_a_project;
    ProjectRecord host_b_project;
    SessionId     host_a_session;
    SessionId     host_b_session;
    {
        ScopedHostKey host_a("host-a");
        std::unique_ptr<WorkspaceRuntime> runtime = fixture.create_at(shared, true);
        ASSERT_NE(runtime, nullptr);
        SessionOptions options;
        options.cwd   = shared;
        options.model = "fake-model";
        options.title = "host a";
        host_a_session = runtime->sessions().createSession(options);
        host_a_project = resolve_project(shared, "shared");
        EXPECT_TRUE(fs::is_regular_file(workspace_lock_path(shared)));

        {
            ScopedHostKey host_b("host-b");
            std::unique_ptr<WorkspaceRuntime> other = fixture.create_at(shared, true);
            ASSERT_NE(other, nullptr);
            options.title = "host b";
            host_b_session = other->sessions().createSession(options);
            host_b_project = resolve_project(shared, "shared");
            EXPECT_TRUE(fs::is_regular_file(workspace_lock_path(shared)));
        }
    }

    EXPECT_NE(host_a_project.id.value, host_b_project.id.value);
    EXPECT_EQ(host_a_project.host, "host-a");
    EXPECT_EQ(host_b_project.host, "host-b");
    EXPECT_TRUE(fs::is_regular_file(project_sessions_root(host_a_project.id) /
                                    host_a_session.value / "events.jsonl"));
    EXPECT_TRUE(fs::is_regular_file(project_sessions_root(host_b_project.id) /
                                    host_b_session.value / "events.jsonl"));
}

TEST(WorkspaceRuntimeReload, InvalidEditKeepsTheLastGoodPolicy) {
    RuntimeFixture fixture;
    std::unique_ptr<WorkspaceRuntime> runtime = fixture.create();
    ASSERT_NE(runtime, nullptr);

    const PermissionRequest request = outside_shell(fixture.workspace.root);
    write_config(fixture.config_path, config_text(true));
    ASSERT_TRUE(runtime->reload_permissions());
    ASSERT_EQ(runtime->policy().evaluate(request), PolicyVerdict::Allow);

    write_config(fixture.config_path, "{ this is not jsonc");
    EXPECT_FALSE(runtime->reload_permissions());
    EXPECT_EQ(runtime->policy().evaluate(request), PolicyVerdict::Allow);
}

} // namespace
