// End-to-end attention delivery for a persisted watch.
//
// A daemon restart resumes watched monitors before the TUI reconnects. The
// monitor's first check is deliberately immediate, so its `notify` event can be
// produced while no Interactive client exists. That notice must not be dropped:
// the watch's whole value is the attention it raises after a restart.

#include <gtest/gtest.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "test_support.hpp"

#include "ymh/agent/watch_service.hpp"
#include "ymh/core/event_bus.hpp"
#include "ymh/host/runtime_paths.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/session/session_manager.hpp"
#include "ymh/session/session_persistence.hpp"
#include "ymh/transport/host_connection.hpp"
#include "ymh/transport/protocol.hpp"

namespace {

namespace fs = std::filesystem;

class EnvScope {
public:
    EnvScope() {
        for (const char* name : {"HOME", "XDG_STATE_HOME", "XDG_CONFIG_HOME", "YMH_RUNTIME_DIR",
                                 "YMH_FAKE_LLM_SCRIPT"}) {
            Entry entry;
            entry.name = name;
            if (const char* value = std::getenv(name); value != nullptr) {
                entry.value = std::string{value};
            }
            entries_.push_back(std::move(entry));
        }
    }

    ~EnvScope() {
        for (const Entry& entry : entries_) {
            if (entry.value.has_value()) {
                ::setenv(entry.name.c_str(), entry.value->c_str(), 1);
            } else {
                ::unsetenv(entry.name.c_str());
            }
        }
    }

    EnvScope(const EnvScope&)            = delete;
    EnvScope& operator=(const EnvScope&) = delete;

    static void set(const char* name, const fs::path& value) {
        ASSERT_EQ(::setenv(name, value.c_str(), 1), 0);
    }

private:
    struct Entry {
        std::string                name;
        std::optional<std::string> value;
    };
    std::vector<Entry> entries_;
};

struct ChildProcess {
    pid_t pid = -1;

    ~ChildProcess() {
        if (pid <= 0) {
            return;
        }
        ::kill(pid, SIGTERM);
        for (int attempt = 0; attempt < 40; ++attempt) {
            int         status = 0;
            const pid_t reaped = ::waitpid(pid, &status, WNOHANG);
            if (reaped == pid) {
                pid = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        ::kill(pid, SIGKILL);
        int status = 0;
        (void)::waitpid(pid, &status, 0);
        pid = -1;
    }
};

struct PathCleanup {
    fs::path path;

    ~PathCleanup() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

fs::path daemon_binary() {
    std::error_code error;
    const fs::path  self = fs::read_symlink("/proc/self/exe", error);
    if (error) {
        return {};
    }
    return self.parent_path().parent_path() / "ymh";
}

std::string read_file(const fs::path& path) {
    std::ifstream     input{path, std::ios::binary};
    if (!input) {
        return {};
    }
    return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

void write_file(const fs::path& path, const std::string& body) {
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    ASSERT_TRUE(output.good());
    output << body;
    ASSERT_TRUE(output.good());
}

std::string diagnostic(const fs::path& root, const fs::path& stderr_path) {
    std::ostringstream text;
    text << "\n--- host.log ---\n" << read_file(ymh::workspace_log_path(root))
         << "\n--- legacy host.log ---\n" << read_file(root / ".ymh" / "host.log")
         << "\n--- daemon stderr ---\n" << read_file(stderr_path);
    return text.str();
}

} // namespace

TEST(WatchNotificationDelivery, SpoolsAttentionUntilTheTuiAttaches) {
    const fs::path binary = daemon_binary();
    if (!fs::is_regular_file(binary)) {
        GTEST_SKIP() << "daemon binary not built: " << binary;
    }

    EnvScope env;
    ymh_test::TempWorkspace workspace;
    ymh_test::TempWorkspace scratch;
    const fs::path          home        = scratch.root / "home";
    const fs::path          state       = scratch.root / "state";
    const fs::path          xdg_config  = scratch.root / "xdg";
    // Keep the AF_UNIX socket path well under sun_path's 108-byte limit; the
    // TempWorkspace root is far too long for a runtime directory.
    const fs::path          runtime =
        fs::path{"/tmp"} / ("ymh-wd-" + std::to_string(static_cast<long long>(::getpid())));
    const fs::path          config      = scratch.root / "config.jsonc";
    const fs::path          script      = scratch.root / "script.json";
    const fs::path          daemon_err  = scratch.root / "daemon.err";
    fs::create_directories(home);
    fs::create_directories(state);
    fs::create_directories(xdg_config);
    fs::create_directories(runtime);
    fs::create_directories(workspace.root / ".ymh");

    write_file(script, R"([
  {"tool_calls":[{"name":"notify","arguments":{"message":"buffered mchat ping"}}]},
  {"text":"quiet"}
])");
    write_file(config, R"({
  "llm": { "provider": "fake", "model": "fake-model", "api_key": "test" },
  "permissions": { "default": "allow", "read": "allow", "write": "allow", "shell": "allow" },
  "logging": { "level": "warning" }
})");
    fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);

    EnvScope::set("HOME", home);
    EnvScope::set("XDG_STATE_HOME", state);
    EnvScope::set("XDG_CONFIG_HOME", xdg_config);
    EnvScope::set("YMH_RUNTIME_DIR", runtime);
    EnvScope::set("YMH_FAKE_LLM_SCRIPT", script);

    // Seed a monitor session in the global store and register a dedicated
    // watch. The daemon resumes both at startup, before our client connects.
    const ymh::ProjectRecord project = ymh::resolve_project(workspace.root, "watch-delivery");
    ymh::SessionId           monitor;
    {
        std::error_code error;
        fs::create_directories(ymh::project_sessions_root(project.id), error);
        ASSERT_FALSE(error);

        ymh::PersistenceConfig persistence;
        persistence.workspace_root  = workspace.root;
        persistence.db_path         = ymh::project_dir(project.id) / "sessions.db";
        persistence.lock_path       = workspace.root / ".ymh" / "daemon.lock";
        persistence.store_lock_path = ymh::project_store_lock_path(project.id);
        persistence.boot_id         = ymh::BootId{"watch-delivery-seed"};

        auto                       store = ymh::SessionPersistence::open(persistence);
        ymh::EventBus              bus;
        ymh::SessionManager        sessions(*store, bus);
        ymh::SessionOptions        options;
        options.cwd               = workspace.root;
        options.serverProfile     = "interactive";
        options.model             = "fake-model";
        options.title             = "watch: delivery";
        options.metadata          = ymh::internal_session_metadata("watch");
        monitor                   = sessions.createSession(options);
    }

    const ymh::SessionId parent{"11111111-1111-4111-8111-111111111111"};
    {
        ymh::WatchSpec watch;
        watch.parent  = parent;
        watch.session = monitor;
        watch.every   = std::chrono::minutes{2};
        watch.prompt  = "check mchat";
        watch.label   = "mchat";
        write_file(ymh::workspace_watch_state_path(workspace.root),
                   ymh::serialize_watch_state({watch}));
    }

    const std::string workspace_id = project.id.value;
    const fs::path    socket       = ymh::local_host_socket_path(workspace_id);
    std::error_code   remove_error;
    fs::remove(socket, remove_error);

    PathCleanup runtime_cleanup{runtime};

    ChildProcess child;
    child.pid = ::fork();
    if (child.pid == 0) {
        const int err = ::open(daemon_err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (err >= 0) {
            (void)::dup2(err, STDOUT_FILENO);
            (void)::dup2(err, STDERR_FILENO);
            ::close(err);
        }
        ::execl(binary.c_str(), binary.c_str(), "--host", "--workspace", workspace_id.c_str(),
                "--root", workspace.root.c_str(), "--config", config.c_str(), nullptr);
        ::_exit(127);
    }
    ASSERT_GT(child.pid, 0);

    const auto socket_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (!fs::exists(socket)) {
        if (std::chrono::steady_clock::now() >= socket_deadline) {
            int         status = 0;
            const pid_t reaped = ::waitpid(child.pid, &status, WNOHANG);
            std::ostringstream state;
            state << "waitpid=" << reaped << " status=" << status;
            if (reaped == 0) {
                state << " child alive";
            }
            state << " runtime_dir_exists="
                  << fs::is_directory(runtime / workspace_id, remove_error);
            FAIL() << "daemon did not bind " << socket << " (" << state.str() << ")"
                   << diagnostic(workspace.root, daemon_err)
                   << "\n--- staged daemon.err ---\n" << read_file(daemon_err);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }

    // The socket is published before `resume_watches()` runs. Give the resumed
    // monitor time to call notify while no client is attached.
    std::this_thread::sleep_for(std::chrono::milliseconds{1500});

    ymh::protocol::HostConnection connection;
    connection.connect(socket.string());
    (void)connection.handshake(ymh::protocol::ServerProfile::Interactive,
                               ymh::protocol::ClientInstanceId{ymh_test::fresh_uuid()});

    std::optional<ymh::protocol::HostNotice> delivered;
    const auto                               notice_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{4};
    while (std::chrono::steady_clock::now() < notice_deadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            notice_deadline - std::chrono::steady_clock::now());
        const std::optional<ymh::protocol::Notification> notification =
            connection.nextNotification(remaining);
        if (!notification.has_value()) {
            break;
        }
        if (notification->method != ymh::protocol::notify::kHostEvent) {
            continue;
        }
        const auto notice = notification->params.get<ymh::protocol::HostNotice>();
        if (notice.kind == ymh::protocol::HostNoticeKind::Notification) {
            delivered = notice;
            break;
        }
    }

    ASSERT_TRUE(delivered.has_value())
        << "no attention notice arrived after attach" << diagnostic(workspace.root, daemon_err);
    ASSERT_TRUE(delivered->session.has_value());
    EXPECT_EQ(delivered->session->value, monitor.value);
    EXPECT_EQ(delivered->detail, "buffered mchat ping");

    try {
        connection.detach();
    } catch (const std::exception&) {
        // The assertion above already passed; teardown is best-effort.
    }
    fs::remove(socket, remove_error);
}
