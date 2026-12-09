// Daemon idle soak: a freshly started `ymh --host` with no supervisors must
// stay near zero CPU. This is the regression guard for the 100%-one-core spin
// (one thread in R) reported against build dd585c2c.
//
// The test is an integration test by necessity: the spin was only observed in
// a real daemon process. The bound is deliberately loose (25% of one core over
// two seconds); a spinning thread consumes a full core.

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/types.h>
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

#include "ymh/host/runtime_paths.hpp"
#include "ymh/session/project_store.hpp"

namespace {

namespace fs = std::filesystem;

std::optional<long long> process_cpu_ticks(pid_t pid) {
    std::ifstream input{"/proc/" + std::to_string(pid) + "/stat"};
    std::string   line;
    if (!std::getline(input, line)) {
        return std::nullopt;
    }
    const std::size_t close = line.rfind(')');
    if (close == std::string::npos) {
        return std::nullopt;
    }
    std::istringstream fields{line.substr(close + 2)};
    std::vector<std::string> values;
    std::string              value;
    while (fields >> value) {
        values.push_back(std::move(value));
    }
    // Fields start at 3 (state); utime is field 14, stime field 15.
    if (values.size() < 13) {
        return std::nullopt;
    }
    try {
        return std::stoll(values[11]) + std::stoll(values[12]);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

struct ChildProcess {
    pid_t pid = -1;

    ~ChildProcess() {
        if (pid <= 0) {
            return;
        }
        ::kill(pid, SIGTERM);
        for (int attempt = 0; attempt < 30; ++attempt) {
            int status = 0;
            const pid_t reaped = ::waitpid(pid, &status, WNOHANG);
            if (reaped == pid) {
                pid = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ::kill(pid, SIGKILL);
        int status = 0;
        (void)::waitpid(pid, &status, 0);
        pid = -1;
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

class ScopedEnv {
public:
    ScopedEnv() = default;
    ~ScopedEnv() {
        for (const Entry& entry : entries_) {
            if (entry.value.has_value()) {
                ::setenv(entry.name.c_str(), entry.value->c_str(), 1);
            } else {
                ::unsetenv(entry.name.c_str());
            }
        }
    }

    ScopedEnv(const ScopedEnv&)            = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

    void set(const char* name, const fs::path& value) {
        if (const char* previous = std::getenv(name); previous != nullptr) {
            entries_.push_back(Entry{name, std::string{previous}});
        } else {
            entries_.push_back(Entry{name, std::nullopt});
        }
        ::setenv(name, value.c_str(), 1);
    }

private:
    struct Entry {
        std::string                name;
        std::optional<std::string> value;
    };
    std::vector<Entry> entries_;
};

struct RemoveAll {
    fs::path path;
    ~RemoveAll() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

std::string read_text(const fs::path& path) {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        return {};
    }
    return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

} // namespace

TEST(DaemonIdle, SharedHomeStartsOneDaemonPerHost) {
    const fs::path binary = daemon_binary();
    if (!fs::is_regular_file(binary)) {
        GTEST_SKIP() << "daemon binary not built: " << binary;
    }

    ymh_test::TempWorkspace scratch;
    const fs::path          home   = scratch.root / "home";
    const fs::path          state  = scratch.root / "state";
    const fs::path          xdg    = scratch.root / "xdg";
    const fs::path          config = scratch.root / "config.jsonc";
    const fs::path          script = scratch.root / "script.json";
    const fs::path          runtime =
        fs::path{"/tmp"} / ("ymh-mh-" + std::to_string(static_cast<long long>(::getpid())));
    fs::create_directories(home);
    fs::create_directories(state);
    fs::create_directories(xdg);
    fs::create_directories(runtime);
    {
        std::ofstream out{script};
        out << R"([{"text":"ok","finish":"stop"}])";
    }
    {
        std::ofstream out{config};
        out << R"({
  "llm": { "provider": "fake", "model": "fake-model", "api_key": "test" },
  "permissions": { "default": "allow", "read": "allow", "write": "allow", "shell": "allow" },
  "logging": { "level": "warning" }
})";
    }
    fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);

    ScopedEnv env;
    env.set("HOME", home);
    env.set("XDG_STATE_HOME", state);
    env.set("XDG_CONFIG_HOME", xdg);
    env.set("YMH_RUNTIME_DIR", runtime);
    env.set("YMH_FAKE_LLM_SCRIPT", script);
    env.set("YMH_HOST_KEY", fs::path{"host-a"});
    const ymh::ProjectRecord host_a = ymh::resolve_project(home, "home");
    env.set("YMH_HOST_KEY", fs::path{"host-b"});
    const ymh::ProjectRecord host_b = ymh::resolve_project(home, "home");
    ASSERT_NE(host_a.id.value, host_b.id.value);

    const fs::path socket_a = ymh::local_host_socket_path(host_a.id.value);
    const fs::path socket_b = ymh::local_host_socket_path(host_b.id.value);
    const fs::path err_a    = scratch.root / "daemon-a.err";
    const fs::path err_b    = scratch.root / "daemon-b.err";
    std::error_code remove_error;
    fs::remove(socket_a, remove_error);
    fs::remove(socket_b, remove_error);

    RemoveAll runtime_cleanup{runtime};
    ChildProcess daemon_a;
    ChildProcess daemon_b;

    const auto start = [&](ChildProcess& child, const ymh::ProjectRecord& project,
                           const char* host_key, const fs::path& error_path) {
        child.pid = ::fork();
        if (child.pid == 0) {
            ::setenv("YMH_HOST_KEY", host_key, 1);
            const int err = ::open(error_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (err >= 0) {
                (void)::dup2(err, STDOUT_FILENO);
                (void)::dup2(err, STDERR_FILENO);
                ::close(err);
            }
            ::execl(binary.c_str(), binary.c_str(), "--host", "--workspace",
                    project.id.value.c_str(), "--root", home.c_str(), "--config",
                    config.c_str(), nullptr);
            ::_exit(127);
        }
        ASSERT_GT(child.pid, 0);
    };
    start(daemon_a, host_a, "host-a", err_a);
    start(daemon_b, host_b, "host-b", err_b);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{8};
    while ((!fs::exists(socket_a) || !fs::exists(socket_b)) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    EXPECT_TRUE(fs::exists(socket_a))
        << "host A daemon did not bind " << socket_a << "\n" << read_text(err_a);
    EXPECT_TRUE(fs::exists(socket_b))
        << "host B daemon did not bind " << socket_b << "\n" << read_text(err_b);
    EXPECT_NE(fs::read_symlink("/proc/" + std::to_string(daemon_a.pid) + "/exe", remove_error),
              fs::path{});
    EXPECT_NE(fs::read_symlink("/proc/" + std::to_string(daemon_b.pid) + "/exe", remove_error),
              fs::path{});
}

TEST(DaemonIdle, NoSupervisorCpuStaysLow) {
    const fs::path binary = daemon_binary();
    if (!fs::is_regular_file(binary)) {
        GTEST_SKIP() << "daemon binary not built: " << binary;
    }

    ymh_test::TempWorkspace workspace;
    ymh_test::TempWorkspace scratch;
    const fs::path          state_dir = scratch.root / "state";
    const fs::path          config_dir = scratch.root / "xdg";
    const fs::path          home_dir = scratch.root / "home";
    const fs::path          config = scratch.root / "config.jsonc";
    const fs::path          script = scratch.root / "script.json";
    fs::create_directories(state_dir);
    fs::create_directories(config_dir);
    fs::create_directories(home_dir);
    {
        std::ofstream out{script};
        out << R"([{"text":"ok","finish":"stop"}])";
    }
    {
        std::ofstream out{config};
        out << R"({
  "llm": { "provider": "fake", "model": "fake-model", "api_key": "test",
           "max_concurrency": 4 },
  "permissions": { "default": "ask", "read": "allow", "write": "ask", "shell": "ask" },
  "logging": { "level": "warning" }
})";
    }
    fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);

    const std::string workspace_id = ymh_test::fresh_uuid();
    const fs::path    socket = ymh::local_host_socket_path(workspace_id);
    fs::remove(socket);

    ChildProcess child;
    child.pid = ::fork();
    if (child.pid == 0) {
        ::setenv("HOME", home_dir.c_str(), 1);
        ::setenv("XDG_STATE_HOME", state_dir.c_str(), 1);
        ::setenv("XDG_CONFIG_HOME", config_dir.c_str(), 1);
        ::setenv("YMH_FAKE_LLM_SCRIPT", script.c_str(), 1);
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDOUT_FILENO);
            (void)::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::execl(binary.c_str(), binary.c_str(), "--host", "--workspace",
                workspace_id.c_str(), "--root", workspace.root.c_str(), "--config",
                config.c_str(), nullptr);
        ::_exit(127);
    }
    ASSERT_GT(child.pid, 0);

    // Wait for the daemon to publish its socket, then let startup settle.
    const auto socket_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!fs::exists(socket)) {
        if (std::chrono::steady_clock::now() >= socket_deadline) {
            FAIL() << "daemon did not bind " << socket;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    const long ticks_per_second = ::sysconf(_SC_CLK_TCK);
    ASSERT_GT(ticks_per_second, 0);
    const std::optional<long long> before = process_cpu_ticks(child.pid);
    ASSERT_TRUE(before.has_value());

    std::this_thread::sleep_for(std::chrono::seconds(1));

    const std::optional<long long> after = process_cpu_ticks(child.pid);
    ASSERT_TRUE(after.has_value()) << "daemon exited during the soak";
    const long long used = *after - *before;
    // 25% of one core for one second; a spinning thread is ticks_per_second.
    EXPECT_LT(used, ticks_per_second / 4)
        << "daemon burned " << used << " ticks in 1 s ("
        << (static_cast<double>(used) / ticks_per_second * 100.0) << "% of one core)";

    fs::remove(socket);
    std::error_code cleanup_error;
    fs::remove_all(socket.parent_path(), cleanup_error);
}
