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

} // namespace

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
