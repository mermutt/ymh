#include "ymh/agent/watch_service.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "ymh/agent/agent_registry.hpp"
#include "ymh/agent/provenance.hpp"
#include "ymh/core/fs.hpp"
#include "ymh/core/logger.hpp"
#include "ymh/core/thread_name.hpp"
#include "ymh/session/events.hpp"

namespace ymh {
namespace {

using Json = nlohmann::json;

constexpr std::string_view kSchema = "ymh.watches/1";
constexpr std::chrono::seconds kMinInterval{10};
constexpr std::chrono::hours   kMaxInterval{24};
constexpr std::size_t          kMaxPromptBytes = 8u * 1024u;
constexpr std::string_view kMonitorProtocol =
    "\n\n---\nWatch monitor protocol (dedicated session; the user does not see this "
    "conversation):\n"
    "- If this check contains anything the user must know, call the `notify` tool once "
    "before your final answer with a one-line summary (channel/sender and the gist, at "
    "most 200 bytes). The tool only rings/shows an alert; it does not send a message.\n"
    "- If there is nothing new, reply exactly `quiet` and do not call notify.\n"
    "- Never post, reply, react, mark read, or edit anything.";

std::string_view trim_ascii(std::string_view text) {
    while (!text.empty() &&
           (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
            text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() &&
           (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
            text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

bool valid_interval(std::chrono::milliseconds interval) noexcept {
    return interval >= kMinInterval && interval <= kMaxInterval;
}

bool valid_prompt(std::string_view prompt) noexcept {
    const std::string_view trimmed = trim_ascii(prompt);
    return !trimmed.empty() && trimmed.size() <= kMaxPromptBytes;
}

bool write_all(int fd, std::string_view body) noexcept {
    std::size_t written = 0;
    while (written < body.size()) {
        const ssize_t count = ::write(fd, body.data() + written, body.size() - written);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    return true;
}

bool replace_atomically(const std::filesystem::path& target, std::string_view body) {
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) {
        return false;
    }
    const std::filesystem::path temp =
        target.string() + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    bool ok = write_all(fd, body);
    if (ok && ::fsync(fd) != 0) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)::unlink(temp.c_str());
        return false;
    }
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        (void)::unlink(temp.c_str());
        return false;
    }
    fsync_parent_directory(target);
    return true;
}

bool parse_int(std::string_view text, std::int64_t& value) noexcept {
    if (text.empty()) {
        return false;
    }
    const char* begin = text.data();
    const char* end   = text.data() + text.size();
    const auto  parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

} // namespace

std::optional<std::chrono::milliseconds> parse_watch_interval(std::string_view text) noexcept {
    const std::string_view trimmed = trim_ascii(text);
    if (trimmed.empty()) {
        return std::nullopt;
    }

    std::size_t digits = 0;
    while (digits < trimmed.size() && trimmed[digits] >= '0' && trimmed[digits] <= '9') {
        ++digits;
    }
    if (digits == 0) {
        return std::nullopt;
    }
    std::int64_t raw = 0;
    if (!parse_int(trimmed.substr(0, digits), raw) || raw <= 0) {
        return std::nullopt;
    }

    std::string suffix{trim_ascii(trimmed.substr(digits))};
    for (char& c : suffix) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    std::int64_t multiplier = 0;
    if (suffix.empty() || suffix == "s" || suffix == "sec" || suffix == "secs" ||
        suffix == "second" || suffix == "seconds") {
        multiplier = 1000;
    } else if (suffix == "ms" || suffix == "millisecond" || suffix == "milliseconds") {
        multiplier = 1;
    } else if (suffix == "m" || suffix == "min" || suffix == "mins" || suffix == "minute" ||
               suffix == "minutes") {
        multiplier = 60 * 1000;
    } else if (suffix == "h" || suffix == "hr" || suffix == "hrs" || suffix == "hour" ||
               suffix == "hours") {
        multiplier = 60 * 60 * 1000;
    } else {
        return std::nullopt;
    }
    if (raw > std::numeric_limits<std::int64_t>::max() / multiplier) {
        return std::nullopt;
    }
    const std::chrono::milliseconds interval{raw * multiplier};
    if (!valid_interval(interval)) {
        return std::nullopt;
    }
    return interval;
}

std::string format_watch_interval(std::chrono::milliseconds interval) {
    const std::int64_t value = std::max<std::int64_t>(0, interval.count());
    if (value % (60 * 60 * 1000) == 0) {
        return std::to_string(value / (60 * 60 * 1000)) + "h";
    }
    if (value % (60 * 1000) == 0) {
        return std::to_string(value / (60 * 1000)) + "m";
    }
    if (value % 1000 == 0) {
        return std::to_string(value / 1000) + "s";
    }
    return std::to_string(value) + "ms";
}

std::string serialize_watch_state(const std::vector<WatchSpec>& watches) {
    Json entries = Json::array();
    for (const WatchSpec& watch : watches) {
        entries.push_back(Json{{"parent", watch.parent.value},
                               {"session", watch.session.value},
                               {"every_ms", watch.every.count()},
                               {"prompt", watch.prompt},
                               {"label", watch.label}});
    }
    return Json{{"schema", std::string{kSchema}}, {"watches", std::move(entries)}}.dump(2) + "\n";
}

std::optional<std::vector<WatchSpec>> parse_watch_state(std::string_view body) {
    Json document;
    try {
        document = Json::parse(body.begin(), body.end());
    } catch (const Json::exception&) {
        return std::nullopt;
    }
    if (!document.is_object() || !document.contains("schema") ||
        !document.at("schema").is_string() ||
        document.at("schema").get<std::string>() != kSchema) {
        return std::nullopt;
    }
    if (!document.contains("watches") || !document.at("watches").is_array()) {
        return std::nullopt;
    }

    std::vector<WatchSpec> watches;
    for (const Json& entry : document.at("watches")) {
        if (!entry.is_object()) {
            return std::nullopt;
        }
        if (!entry.contains("session") || !entry.at("session").is_string() ||
            !entry.contains("every_ms") || !entry.at("every_ms").is_number_integer() ||
            !entry.contains("prompt") || !entry.at("prompt").is_string()) {
            return std::nullopt;
        }
        WatchSpec watch;
        watch.session.value = entry.at("session").get<std::string>();
        // Legacy schema-1 entries are in-session watches: the registering
        // session and the monitor session are the same.
        watch.parent.value = entry.contains("parent") && entry.at("parent").is_string()
                                 ? entry.at("parent").get<std::string>()
                                 : watch.session.value;
        watch.every = std::chrono::milliseconds{entry.at("every_ms").get<std::int64_t>()};
        watch.prompt = entry.at("prompt").get<std::string>();
        if (entry.contains("label") && entry.at("label").is_string()) {
            watch.label = entry.at("label").get<std::string>();
        }
        if (watch.parent.value.empty() || watch.session.value.empty() ||
            !valid_interval(watch.every) || !valid_prompt(watch.prompt)) {
            return std::nullopt;
        }
        watches.push_back(std::move(watch));
    }
    return watches;
}

WatchService::WatchService(Lookup lookup, std::filesystem::path state_path, Logger& logger,
                           bool start_worker)
    : WatchService(std::move(lookup), Create{}, Resume{}, std::move(state_path), logger,
                   start_worker) {}

WatchService::WatchService(Lookup lookup, Create create, Resume resume,
                           std::filesystem::path state_path, Logger& logger, bool start_worker)
    : lookup_(std::move(lookup)),
      create_(std::move(create)),
      resume_(std::move(resume)),
      state_path_(std::move(state_path)),
      logger_(logger) {
    load();
    if (start_worker) {
        worker_ = std::thread([this] { run(); });
    }
}

WatchService::WatchService(AgentRegistry& agents, std::filesystem::path state_path, Logger& logger)
    : WatchService(
          [&agents](const SessionId& session) { return agents.findShared(session); },
          std::move(state_path), logger) {}

WatchService::~WatchService() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        changed_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void WatchService::load() {
    if (state_path_.empty()) {
        return;
    }
    std::error_code error;
    if (!std::filesystem::exists(state_path_, error) || error) {
        return;
    }
    std::ifstream input{state_path_, std::ios::binary};
    if (!input) {
        logger_.warn("watch: cannot open " + state_path_.string());
        return;
    }
    const std::string body{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
    const std::optional<std::vector<WatchSpec>> parsed = parse_watch_state(body);
    if (!parsed.has_value()) {
        logger_.warn("watch: ignoring malformed " + state_path_.string());
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const WatchSpec& watch : *parsed) {
        watches_[watch.parent.value] = Entry{watch, now + watch.every};
    }
    if (!watches_.empty()) {
        logger_.info("watch: restored " + std::to_string(watches_.size()) + " registration(s)");
    }
}

bool WatchService::set(const SessionId& parent, std::chrono::milliseconds every,
                       std::string prompt, std::string label) {
    if (parent.value.empty() || !valid_interval(every) || !valid_prompt(prompt)) {
        return false;
    }
    std::string normalized_prompt{trim_ascii(prompt)};
    std::string normalized_label{trim_ascii(label)};
    if (normalized_label.size() > 120) {
        normalized_label.resize(120);
    }

    SessionId monitor;
    bool      fresh = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto                  it = watches_.find(parent.value);
        if (it != watches_.end()) {
            monitor = it->second.spec.session;
            // A schema-1 watch ran in the registering session. Re-registering
            // with a Create callback upgrades it to a dedicated monitor.
            if (create_ && monitor.value == parent.value) {
                monitor.value.clear();
            }
        }
    }
    if (monitor.value.empty()) {
        if (create_) {
            const std::optional<SessionId> created = create_(parent, normalized_label);
            if (!created.has_value() || created->value.empty()) {
                return false;
            }
            monitor = *created;
        } else {
            monitor = parent;
        }
        fresh = true;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        WatchSpec spec{parent, monitor, every, std::move(normalized_prompt),
                       std::move(normalized_label)};
        const auto now = std::chrono::steady_clock::now();
        watches_[parent.value] = Entry{std::move(spec), fresh ? now : now + every};
        changed_               = true;
        if (!persist_locked()) {
            logger_.warn("watch: cannot persist " + state_path_.string());
        }
    }
    cv_.notify_all();
    return true;
}

bool WatchService::clear(const SessionId& id) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        removed = watches_.erase(id.value) > 0;
        if (!removed) {
            // The user may ask the dedicated monitor session to stop; find the
            // registration by its monitor session id.
            for (auto it = watches_.begin(); it != watches_.end(); ++it) {
                if (it->second.spec.session.value == id.value) {
                    watches_.erase(it);
                    removed = true;
                    break;
                }
            }
        }
        if (removed) {
            changed_ = true;
            if (!persist_locked()) {
                logger_.warn("watch: cannot persist " + state_path_.string());
            }
        }
    }
    if (removed) {
        cv_.notify_all();
    }
    return removed;
}

std::optional<WatchSpec> WatchService::get(const SessionId& parent) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = watches_.find(parent.value);
    if (it == watches_.end()) {
        return std::nullopt;
    }
    return it->second.spec;
}

std::vector<WatchSpec> WatchService::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<WatchSpec> result;
    result.reserve(watches_.size());
    for (const auto& [key, entry] : watches_) {
        (void)key;
        result.push_back(entry.spec);
    }
    return result;
}

bool WatchService::has_watches() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !watches_.empty();
}

void WatchService::resume_persisted() {
    if (!resume_) {
        return;
    }
    std::vector<WatchSpec> specs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto                  now = std::chrono::steady_clock::now();
        specs.reserve(watches_.size());
        for (auto& [key, entry] : watches_) {
            (void)key;
            // Recover missed checks: a daemon restart should run the watch once
            // promptly, then resume the normal interval. The host calls this
            // after the transport and MCP wiring are ready.
            entry.next = now;
            specs.push_back(entry.spec);
        }
        changed_ = true;
    }

    std::vector<SessionId> to_resume;
    for (const WatchSpec& spec : specs) {
        if (create_ && spec.parent.value == spec.session.value) {
            // Schema-1 watch: reopen the registering session so its header is
            // available, then move future checks into a dedicated monitor.
            try {
                resume_(spec.parent);
            } catch (const std::exception& error) {
                logger_.warn("watch: cannot reopen " + spec.parent.value + ": " + error.what());
            }
            const std::optional<SessionId> monitor = create_(spec.parent, spec.label);
            if (monitor.has_value() && !monitor->value.empty()) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    const auto it = watches_.find(spec.parent.value);
                    if (it != watches_.end()) {
                        it->second.spec.session = *monitor;
                        if (!persist_locked()) {
                            logger_.warn("watch: cannot persist " + state_path_.string());
                        }
                    }
                }
                to_resume.push_back(*monitor);
                continue;
            }
        }
        to_resume.push_back(spec.session);
    }

    for (const SessionId& session : to_resume) {
        try {
            resume_(session);
        } catch (const std::exception& error) {
            logger_.warn("watch: cannot reopen " + session.value + ": " + error.what());
        }
    }
    cv_.notify_all();
}

bool WatchService::persist_locked() const {
    if (state_path_.empty()) {
        return true;
    }
    std::vector<WatchSpec> watches;
    watches.reserve(watches_.size());
    for (const auto& [key, entry] : watches_) {
        (void)key;
        watches.push_back(entry.spec);
    }
    return replace_atomically(state_path_, serialize_watch_state(watches));
}

void WatchService::run() {
    set_current_thread_name("ymh-watch");
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        if (watches_.empty()) {
            changed_ = false;
            cv_.wait(lock, [this] { return stop_ || changed_; });
            continue;
        }

        auto next = watches_.begin();
        for (auto it = std::next(watches_.begin()); it != watches_.end(); ++it) {
            if (it->second.next < next->second.next) {
                next = it;
            }
        }
        if (cv_.wait_until(lock, next->second.next,
                           [this] { return stop_ || changed_; })) {
            if (stop_) {
                break;
            }
            changed_ = false;
            continue;
        }
        if (stop_) {
            break;
        }

        lock.unlock();
        tick(std::chrono::steady_clock::now());
        lock.lock();
    }
}

void WatchService::tick(std::chrono::steady_clock::time_point now) {
    std::vector<WatchSpec> due;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [key, entry] : watches_) {
            (void)key;
            if (entry.next <= now) {
                due.push_back(entry.spec);
                entry.next = now + entry.spec.every;
            }
        }
    }
    for (const WatchSpec& spec : due) {
        fire(spec);
    }
}

void WatchService::fire(const WatchSpec& spec) {
    std::shared_ptr<Agent> agent = lookup_ ? lookup_(spec.session) : nullptr;
    if (!agent || agent->disposed()) {
        return;
    }
    const AgentState state = agent->state();
    // A failed monitor turn leaves the agent in the terminal `Error` state.
    // `send()`/`enqueue()` resets that to Idle and starts a fresh turn, so a
    // transient provider failure must not wedge the watch until the daemon
    // restarts. Busy states still skip this tick instead of stacking turns.
    if (state != AgentState::Idle && state != AgentState::Error) {
        return;
    }
    if (agent->hasPendingWork()) {
        return;
    }

    try {
        Message message;
        message.role = Role::User;
        ContentBlock block;
        block.kind = ContentBlockKind::Text;
        block.text = spec.prompt + std::string{kMonitorProtocol};
        message.content.push_back(std::move(block));
        message.source = plugin_message_source("watch", ContextFormed{});
        if (agent->send(std::move(message)) != InboxResult::Accepted) {
            logger_.warn("watch: prompt for " + spec.session.value + " was not accepted");
        } else if (agent->state() == AgentState::Error) {
            // The next tick retries an Error agent (see the guard above); log the
            // failure because the monitor session itself is not user-visible.
            logger_.warn("watch: monitor check for " + spec.session.value +
                         " failed; retrying next interval");
        }
    } catch (const std::exception& error) {
        // A watch is advisory: a lost lease or store failure must never take
        // down the daemon from its worker thread.
        logger_.warn("watch: prompt for " + spec.session.value + " failed: " + error.what());
    }
}

} // namespace ymh
