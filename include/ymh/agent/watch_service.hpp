#pragma once

// Session-scoped recurring prompts. A `watch` registration is owned by the
// daemon and creates a dedicated monitor session for the recurring prompt, so
// the session where the user asked for the watch stays clean. The monitor only
// fires when its agent is Idle and has no queued work; a busy or waiting
// session skips that tick rather than stacking turns. Registrations persist
// under <workspace>/.ymh/watches.<host>.json and survive a daemon restart.
// The host qualifier keeps two servers sharing an NFS home from duplicating
// each other's watches.
//
// A schema-1 registration (no parent) was an in-session watch; the daemon
// migrates it to a monitor on startup when it can reopen the registering
// session.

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
    // The session that registered the watch (where the user issued the
    // prompt). `session` is the dedicated monitor session that receives the
    // recurring prompt; they are equal for legacy in-session watches.
    SessionId                parent;
    SessionId                session;
    std::chrono::milliseconds every{5 * 60 * 1000};
    std::string              prompt;
    std::string              label;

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
    // Creates the dedicated monitor session for a watch. Empty in tests/legacy
    // runtimes, where the registering session is used directly.
    using Create =
        std::function<std::optional<SessionId>(const SessionId& parent, std::string_view label)>;
    // Called once per persisted watch on startup so a daemon restart reopens
    // the monitored session. Empty in headless/test runtimes.
    using Resume = std::function<void(const SessionId&)>;

    WatchService(Lookup lookup, std::filesystem::path state_path, Logger& logger,
                 bool start_worker = true);
    WatchService(Lookup lookup, Create create, Resume resume, std::filesystem::path state_path,
                 Logger& logger, bool start_worker = true);
    WatchService(AgentRegistry& agents, std::filesystem::path state_path, Logger& logger);
    ~WatchService();

    WatchService(const WatchService&) = delete;
    WatchService& operator=(const WatchService&) = delete;

    // Fires every registration whose next due time is <= `now` and reschedules
    // it one interval later. The worker calls this; exposed for deterministic
    // tests (construct with start_worker=false).
    void tick(std::chrono::steady_clock::time_point now);

    // Registers or replaces the watch owned by `parent`. With a Create callback
    // this creates a dedicated monitor session on first registration; without
    // one the parent is used as the monitor (legacy/tests).
    bool set(const SessionId& parent, std::chrono::milliseconds every, std::string prompt,
             std::string label = {});
    bool clear(const SessionId& parent);

    // Reopens every persisted watch's session. The daemon calls this once after
    // installing the permission resolver, so resumed agents capture it. A
    // headless runtime never calls it.
    void resume_persisted();

    [[nodiscard]] std::optional<WatchSpec> get(const SessionId& parent) const;
    [[nodiscard]] std::vector<WatchSpec>   list() const;
    // True while at least one registration exists. The daemon treats this as a
    // persistent owner interest so a watched workspace does not self-shutdown
    // when the TUI is viewing another project.
    [[nodiscard]] bool has_watches() const;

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
    Create                                       create_;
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
