#pragma once

// Session-scoped recurring prompts. A `watch` registration is owned by the
// daemon and sends its prompt back to the SAME session on an interval, so the
// user can ask "check mchat every 5 minutes" once and keep working elsewhere.
//
// The service only fires when the agent is Idle and has no queued work; a busy
// or waiting-for-input session skips that tick rather than stacking turns. The
// registration is persisted under <workspace>/.ymh/watches.json and survives a
// daemon restart; the next tick is always one interval after startup, never an
// immediate replay.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ymh/agent/agent.hpp"
#include "ymh/session/ids.hpp"

namespace ymh {

class AgentRegistry;
class Logger;

struct WatchSpec {
    SessionId                session;
    std::chrono::milliseconds every{5 * 60 * 1000};
    std::string              prompt;

    bool operator==(const WatchSpec&) const = default;
};

// "30s" | "5m" | "1h" | a bare seconds count. Bounded [10s, 24h].
[[nodiscard]] std::optional<std::chrono::milliseconds>
parse_watch_interval(std::string_view text) noexcept;

// Compact form for tool output: "30s", "5m", "1h".
[[nodiscard]] std::string format_watch_interval(std::chrono::milliseconds interval);

// Persistence document helpers (exposed for tests).
[[nodiscard]] std::string serialize_watch_state(const std::vector<WatchSpec>& watches);
[[nodiscard]] std::optional<std::vector<WatchSpec>> parse_watch_state(std::string_view body);

class WatchService {
public:
    using Lookup = std::function<std::shared_ptr<Agent>(const SessionId&)>;
    // Called once per persisted watch on startup so a daemon restart reopens
    // the monitored session. Empty in headless/test runtimes.
    using Resume = std::function<void(const SessionId&)>;

    WatchService(Lookup lookup, std::filesystem::path state_path, Logger& logger,
                 bool start_worker = true);
    WatchService(Lookup lookup, Resume resume, std::filesystem::path state_path, Logger& logger,
                 bool start_worker = true);
    WatchService(AgentRegistry& agents, std::filesystem::path state_path, Logger& logger);
    ~WatchService();

    WatchService(const WatchService&) = delete;
    WatchService& operator=(const WatchService&) = delete;

    // Fires every registration whose next due time is <= `now` and reschedules
    // it one interval later. The worker calls this; exposed for deterministic
    // tests (construct with start_worker=false).
    void tick(std::chrono::steady_clock::time_point now);

    // Registers or replaces the session's watch. Returns false only for an
    // invalid interval/prompt; a persistence failure is logged but leaves the
    // in-memory watch active.
    bool set(const SessionId& session, std::chrono::milliseconds every, std::string prompt);
    bool clear(const SessionId& session);

    // Reopens every persisted watch's session. The daemon calls this once after
    // installing the permission resolver, so resumed agents capture it. A
    // headless runtime never calls it.
    void resume_persisted();

    [[nodiscard]] std::optional<WatchSpec> get(const SessionId& session) const;
    [[nodiscard]] std::vector<WatchSpec>   list() const;

private:
    struct Entry {
        WatchSpec                             spec;
        std::chrono::steady_clock::time_point next;
    };

    void load();
    void run();
    void fire(const WatchSpec& spec);
    bool persist_locked() const;

    Lookup                                       lookup_;
    Resume                                       resume_;
    std::filesystem::path                        state_path_;
    Logger&                                      logger_;
    mutable std::mutex                           mutex_;
    std::condition_variable                      cv_;
    std::map<std::string, Entry, std::less<>>    watches_;
    bool                                         stop_ = false;
    bool                                         changed_ = false;
    std::thread                                  worker_;
};

} // namespace ymh
