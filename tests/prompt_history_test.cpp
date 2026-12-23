// Input history is shared across sessions and persisted across restarts, so
// old prompts stay reachable after `/new` and after relaunching the TUI.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#include <ftxui/component/event.hpp>
#include <nlohmann/json.hpp>

#include "test_support.hpp"

#include "ymh/registry/registry.hpp"
#include "ymh/transport/protocol.hpp"
#include "ymh/ui/supervisor_harness.hpp"
#include "ymh/ui/ui_model.hpp"

namespace {

using namespace ymh;
using namespace ymh::ui;
using namespace std::chrono_literals;

class TempDir {
public:
    TempDir() {
        static std::uint64_t counter = 0;
        const std::int64_t   stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("ymh-history-" + std::to_string(stamp) + "-" + std::to_string(++counter));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

AttachIdentity test_identity() {
    return AttachIdentity{protocol::ClientInstanceId{"history-ui"},
                          protocol::ClientRole::Supervisor};
}

RegistryConfig registry_config(const std::filesystem::path& root) {
    RegistryConfig config;
    config.db_path             = root / ".state" / "ymh" / "registry.db";
    config.lock_path           = root / ".state" / "ymh" / "registry.lock";
    config.workspace_roots     = {};
    config.lock_retry_budget   = 200ms;
    config.lock_retry_interval = 5ms;
    return config;
}

SupervisorWorkspace spec_for(const WorkspaceRecord& record, std::string boot_id) {
    SupervisorWorkspace spec;
    spec.id          = record.id;
    spec.cwd         = record.canonicalPath.string();
    spec.title       = record.displayTitle;
    spec.socket_path = (record.canonicalPath / ".ymh" / "host.sock").string();
    spec.boot_id     = std::move(boot_id);
    return spec;
}

struct HistoryFixture {
    explicit HistoryFixture()
        : previous_home(std::getenv("HOME") == nullptr ? std::string{} : std::getenv("HOME")),
          root(), registry(WorkspaceRegistry::open(registry_config(root.path()))) {
        const std::filesystem::path home = root.path() / "home";
        std::filesystem::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
        std::filesystem::create_directories(root.path() / "ws");
        row       = registry->registerWorkspace(root.path() / "ws", "history");
        workspace = row.id;
        launch();
    }

    ~HistoryFixture() {
        if (previous_home.empty()) {
            ::unsetenv("HOME");
        } else {
            ::setenv("HOME", previous_home.c_str(), 1);
        }
    }

    void launch() {
        SupervisorRunOptions options;
        options.registry = registry.get();
        options.identity = test_identity();
        harness          = make_supervisor_harness(std::move(options));

        WorkspaceModel model;
        model.id           = workspace;
        model.title        = "history";
        model.cwd          = (root.path() / "ws").string();
        model.daemonStatus = DaemonStatus::Attached;
        model.live         = true;
        SessionCell cell;
        cell.id = session;
        model.sessions.push_back(cell);
        harness->seed_active_workspace(model);
        harness->activate_session(workspace, session);

        harness->on_scan({spec_for(row, "boot-a")});
        drain_fully();
        harness->drop_connection(workspace);
        harness->install_session_list_reply(nlohmann::json::array(), 0);
        harness->on_link_state(workspace, SupervisorLinkState::Attached, "test");
        drain_fully();
    }

    void restart() {
        harness.reset();
        launch();
    }

    void drain_fully(int times = 4) {
        for (int index = 0; index < times; ++index) {
            harness->drain_actions();
        }
    }

    SessionUiState& state() {
        SessionUiState* value = harness->mutable_model().session(session);
        EXPECT_NE(value, nullptr);
        return *value;
    }

    std::string                        previous_home;
    TempDir                            root;
    std::unique_ptr<WorkspaceRegistry> registry;
    WorkspaceRecord                    row;
    WorkspaceId                        workspace;
    SessionId                          session{"history-session"};
    std::unique_ptr<SupervisorHarness> harness;
};

TEST(PromptHistory, PromptSurvivesRestart) {
    HistoryFixture fixture;
    fixture.harness->submit("first prompt");
    ASSERT_EQ(fixture.state().input.history.size(), 1U);

    fixture.restart();
    ASSERT_EQ(fixture.state().input.history.size(), 1U);
    EXPECT_EQ(fixture.state().input.history.front(), "first prompt");
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::ArrowUp));
    EXPECT_EQ(fixture.state().input.draft, "first prompt");
}

TEST(PromptHistory, PromptSurvivesNewSession) {
    HistoryFixture fixture;
    fixture.harness->submit("old prompt");
    fixture.harness->install_method_reply(
        std::string(protocol::method::kSessionCreate),
        nlohmann::json{{"session", "second-session"}}, 0);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlN));
    fixture.drain_fully();

    const SessionId second{"second-session"};
    SessionUiState* state = fixture.harness->mutable_model().session(second);
    ASSERT_NE(state, nullptr);
    ASSERT_EQ(state->input.history.size(), 1U);
    EXPECT_EQ(state->input.history.front(), "old prompt");
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::ArrowUp));
    EXPECT_EQ(state->input.draft, "old prompt");
}

TEST(PromptHistory, ModelSharesHistoryAcrossSessions) {
    UiModel model;
    model.activeWorkspaceId = WorkspaceId{"ws"};
    const SessionId first{"first"};
    const SessionId second{"second"};
    model.apply(UiEvent{UserMessage{first, "m1", "shared prompt"}});

    SessionUiState& next = model.ensureSessionIn(WorkspaceId{"ws"}, second);
    ASSERT_EQ(next.input.history.size(), 1U);
    EXPECT_EQ(next.input.history.front(), "shared prompt");
}

} // namespace
