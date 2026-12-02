// Thread-name instrumentation. `pthread_setname_np` names the OS thread so a
// 100%-CPU daemon can be identified with `ps -L -o tid,comm,stat,pcpu` without
// attaching a profiler.

#include <gtest/gtest.h>

#include <pthread.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>

#include "ymh/agent/turn_executor.hpp"
#include "ymh/core/thread_name.hpp"

namespace {

std::string current_thread_name() {
    char buffer[16] = {};
    (void)pthread_getname_np(pthread_self(), buffer, sizeof(buffer));
    return buffer;
}

std::set<std::string> process_thread_names() {
    std::set<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
        std::ifstream input{entry.path() / "comm"};
        std::string   name;
        if (std::getline(input, name)) {
            names.insert(name);
        }
    }
    return names;
}

} // namespace

TEST(ThreadName, SetsTheCurrentThreadName) {
    std::string observed;
    std::thread worker([&] {
        ymh::set_current_thread_name("ymh-test-thread");
        observed = current_thread_name();
    });
    worker.join();
    EXPECT_EQ(observed, "ymh-test-thread");
}

TEST(ThreadName, TruncatesToTheLinuxLimit) {
    std::string observed;
    std::thread worker([&] {
        ymh::set_current_thread_name("ymh-very-long-thread-name");
        observed = current_thread_name();
    });
    worker.join();
    EXPECT_EQ(observed, "ymh-very-long-t");
}

TEST(ThreadName, TurnExecutorWorkersAreNamed) {
    ymh::TurnExecutor executor(2, 2);
    std::set<std::string> names;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        names = process_thread_names();
        if (names.count("ymh-turn-0") != 0 && names.count("ymh-turn-1") != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_NE(names.count("ymh-turn-0"), 0U);
    EXPECT_NE(names.count("ymh-turn-1"), 0U);
    EXPECT_EQ(executor.drain(std::chrono::seconds(1)),
              ymh::TurnExecutor::DrainResult::Quiesced);
}
