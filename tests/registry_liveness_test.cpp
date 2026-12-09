// The project index has no SQLite registry: liveness is the local runtime
// socket plus the per-project daemon lock.

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "test_support.hpp"

#include "ymh/host/runtime_paths.hpp"
#include "ymh/registry/liveness.hpp"
#include "ymh/registry/registry.hpp"
#include "ymh/session/project_store.hpp"

namespace {

using ymh::HostLiveness;
using ymh::RegistryConfig;
using ymh::WorkspaceRegistry;
using ymh_test::TempWorkspace;

class RegistryTest : public ::testing::Test {
protected:
    RegistryTest() : previous_home_(std::getenv("HOME") == nullptr
                                        ? std::string{}
                                        : std::getenv("HOME")) {
        const std::filesystem::path home = workspace_.root / "home";
        std::filesystem::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
    }
    ~RegistryTest() override {
        if (previous_home_.empty()) {
            ::unsetenv("HOME");
        } else {
            ::setenv("HOME", previous_home_.c_str(), 1);
        }
    }

    ymh::RegistryConfig config() const {
        RegistryConfig result;
        result.db_path   = workspace_.root / "state" / "registry.db";
        result.lock_path = workspace_.root / "state" / "registry.lock";
        return result;
    }

    TempWorkspace workspace_;
    std::string   previous_home_;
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

TEST_F(RegistryTest, NoSqliteRegistryIsCreated) {
    auto registry = WorkspaceRegistry::open(config());
    EXPECT_TRUE(registry->isInitialized());
    EXPECT_FALSE(std::filesystem::exists(config().db_path));
    EXPECT_FALSE(std::filesystem::exists(config().lock_path));
}

TEST_F(RegistryTest, HostQualifiedDaemonLocksAreIndependent) {
    std::filesystem::create_directories(workspace_.root / ".ymh");

    ScopedHostKey host_a("host-a");
    const std::filesystem::path lock_a = ymh::workspace_lock_path(workspace_.root);
    const int lock_fd = ::open(lock_a.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    ASSERT_GE(lock_fd, 0);
    ASSERT_EQ(::flock(lock_fd, LOCK_EX | LOCK_NB), 0);
    EXPECT_TRUE(ymh::probeWorkspaceLock(workspace_.root, false).held);

    {
        ScopedHostKey host_b("host-b");
        EXPECT_FALSE(ymh::probeWorkspaceLock(workspace_.root, false).held);
    }

    EXPECT_TRUE(ymh::probeWorkspaceLock(workspace_.root, false).held);
    ASSERT_EQ(::flock(lock_fd, LOCK_UN), 0);
    ::close(lock_fd);
}

TEST_F(RegistryTest, SocketAndDaemonLockDriveLiveness) {
    std::filesystem::create_directories(workspace_.root / ".ymh");
    auto registry = WorkspaceRegistry::open(config());
    const auto record = registry->registerWorkspace(workspace_.root, "test project");

    const std::filesystem::path socket = ymh::local_host_socket_path(record.id.value);
    std::filesystem::remove(socket);
    const int server = ::socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_GE(server, 0);
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    ASSERT_LT(socket.string().size(), sizeof(address.sun_path));
    std::strncpy(address.sun_path, socket.c_str(), sizeof(address.sun_path) - 1);
    ASSERT_EQ(::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(server, 1), 0);

    EXPECT_EQ(registry->probeLiveness(record.id), HostLiveness::Live);

    ::close(server);
    ::unlink(socket.c_str());

    const std::filesystem::path lock = workspace_.root / ".ymh" / "daemon.lock";
    const int lock_fd = ::open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    ASSERT_GE(lock_fd, 0);
    ASSERT_EQ(::flock(lock_fd, LOCK_EX | LOCK_NB), 0);
    EXPECT_EQ(registry->probeLiveness(record.id), HostLiveness::Remote);
    EXPECT_FALSE(registry->reapHost(record.id));
    ASSERT_EQ(::flock(lock_fd, LOCK_UN), 0);
    ::close(lock_fd);

    // No lock and no socket: no daemon exists.
    EXPECT_EQ(registry->probeLiveness(record.id), HostLiveness::Absent);
    EXPECT_FALSE(registry->reapHost(record.id));

    // A socket path with no owner is stale residue; reap removes it.
    {
        std::ofstream file{socket};
        file << "stale\n";
    }
    EXPECT_EQ(registry->probeLiveness(record.id), HostLiveness::Stale);
    EXPECT_TRUE(registry->reapHost(record.id));
    EXPECT_FALSE(std::filesystem::exists(socket));
}

} // namespace
