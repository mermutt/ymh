#include "ymh/ui/supervisor.hpp"

#include "ymh/config/config.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/dom/selection.hpp>
#include <ftxui/screen/screen.hpp>
#include <unistd.h>

#include <fcntl.h>
#include <nlohmann/json.hpp>

#include "ymh/agent/message.hpp"
#include "ymh/agent/prompt_images.hpp"
#include "ymh/agent/watch_service.hpp"
#include "ymh/cli/wiring.hpp"
#include "ymh/execution/output.hpp"
#include "ymh/execution/process.hpp"
#include "ymh/llm/redaction.hpp"
#include "ymh/registry/registry.hpp"
#include "ymh/session/events.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/session/session.hpp"
#include "ymh/session/session_persistence.hpp"
#include "ymh/transport/protocol.hpp"
#include "ymh/ui/command_registry.hpp"
#include "ymh/ui/composer_text.hpp"
#include "ymh/ui/context_request.hpp"
#include "ymh/ui/permission_mode.hpp"
#include "ymh/ui/session_catalog.hpp"
#include "ymh/ui/session_export.hpp"
#include "ymh/ui/status_format.hpp"
#include "ymh/ui/supervisor_connection.hpp"
#include "ymh/ui/supervisor_harness.hpp"
#include "ymh/ui/supervisor_presence.hpp"
#include "ymh/ui/terminal_layer.hpp"
#include "ymh/ui/ui_event_adapter.hpp"
#include "ymh/ui/ui_model.hpp"
#include "ymh/ui/ui_render.hpp"

namespace ymh::ui {
namespace {

constexpr std::chrono::milliseconds kFrameInterval{50};
constexpr std::chrono::milliseconds kMaxFrameDelta{250};
// 48-D2.4: a lone Esc arms the interrupt for this long before disarming.
constexpr std::chrono::milliseconds kEscArmTimeout{3000};
// RB-18: idle presence heartbeats are serviced by a non-repainting closure at
// this cadence (well under the 5s owner heartbeat interval), so an idle TUI
// never wakes the renderer.
constexpr std::chrono::milliseconds kPresencePostInterval{1000};
// RB-12/RB-18: a modal's resolving keystroke is consumed by the modal, but a
// paste/burst continues after it. Printable input is suppressed for this long
// after a modal closes. The tail of a burst rides in the *same* input batch as
// the resolving key, so it is processed within microseconds of it; 25 ms is
// ~1000x that same-batch margin, so it covers the tail with room to spare while
// staying far below the ~100 ms a person needs before typing the next deliberate
// key, so real input is never lost. The window is wall-clock based, so it
// self-expires even when no repaint is scheduled (RB-18 removed the periodic
// repaint).
constexpr std::chrono::milliseconds kModalTailWindow{25};
constexpr std::chrono::milliseconds kExitQueryMargin{500};
constexpr std::chrono::milliseconds kOwnershipRetryInterval{100};
constexpr int kContextScrollPage = 6;
constexpr int kWheelScrollLines = 3;
// `@` completion is a cached, bounded workspace walk. Heavy generated trees are
// skipped so the first mention cannot stall the composer on a large checkout.
constexpr std::size_t kMentionIndexLimit = 20'000;
constexpr std::size_t kMentionHintLimit  = 8;
constexpr std::chrono::milliseconds kUserShellTimeout{120'000};
constexpr std::size_t kUserShellOutputLimit = 8u * 1024u;

// Prompt history is shared across every session and workspace and persists in
// the global ymh store, so ArrowUp/ArrowDown keep reaching old prompts after a
// restart or `/new`. One JSON string per line keeps multi-line prompts intact.
std::filesystem::path prompt_history_path() {
    try {
        return global_project_root() / "prompt_history.jsonl";
    } catch (const std::exception&) {
        return {};
    }
}

std::vector<std::string> load_prompt_history() {
    std::vector<std::string> lines;
    const std::filesystem::path path = prompt_history_path();
    if (path.empty()) {
        return lines;
    }
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        return lines;
    }
    std::string raw;
    while (std::getline(input, raw)) {
        if (raw.empty()) {
            continue;
        }
        try {
            const nlohmann::json parsed = nlohmann::json::parse(raw);
            if (!parsed.is_string()) {
                continue;
            }
            std::string text = parsed.get<std::string>();
            if (!text.empty()) {
                lines.push_back(std::move(text));
            }
        } catch (const nlohmann::json::exception&) {
            // Ignore a corrupt/truncated line rather than losing the rest.
        }
    }
    return lines;
}

void persist_prompt_history_line(const std::string& line) {
    if (line.empty()) {
        return;
    }
    const std::filesystem::path path = prompt_history_path();
    if (path.empty()) {
        return;
    }
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
        return;
    }
    std::filesystem::permissions(path.parent_path(), std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    const std::string body = nlohmann::json(line).dump() + "\n";
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    std::size_t offset = 0;
    while (offset < body.size()) {
        const ssize_t written =
            ::write(fd, body.data() + offset, body.size() - offset);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (written == 0) {
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    (void)::close(fd);
}

struct MentionFile {
    std::string path;       // '/'-separated, workspace-relative
    bool        directory = false;
};

bool skip_mention_directory(std::string_view name) {
    return name == ".git" || name == ".ymh" || name == "node_modules" ||
           name == ".cache" || name == ".venv" || name == "venv" ||
           name == "__pycache__" || name == ".idea" || name == ".vscode" ||
           name == "target" || name == "dist" || name == "build" ||
           name.rfind("build-", 0) == 0;
}

std::string ascii_lower(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

// 66-D3: bracketed-paste reassembly. The terminal wraps a paste in
// `ESC [ 200 ~` … `ESC [ 201 ~`; FTXUI (no native support) delivers the two
// markers as `Event::Special` and the body as a run of `Character`/`Special`
// events. The open marker, body and close marker are contiguous. A byte cap
// bounds the buffer; an idle gap longer than this flushes a truncated paste
// back to normal handling so a missing close marker cannot swallow later keys.
constexpr std::size_t kMaxPasteBytes{8u * 1024u * 1024u};
constexpr std::chrono::milliseconds kPasteIdleFlush{500};
inline constexpr std::string_view kBracketedPasteOpen  = "\x1b[200~";
inline constexpr std::string_view kBracketedPasteClose = "\x1b[201~";

// 66-D5: restore DECRST 2004 from an async signal handler. FTXUI's own
// `Install()` owns SIGINT/SIGTERM/SIGSEGV/SIGILL/SIGABRT/SIGFPE and turns them
// into a graceful loop exit (`Exit()` -> `PostMain` -> `Uninstall`), after which
// `run_loop` calls `leaveBracketedPaste`; the guard therefore only needs the two
// catchable signals FTXUI does not install: SIGHUP and SIGQUIT.
// `write`/`sigaction`/`kill`/`getpid` are async-signal-safe; the signal is
// re-delivered with the default disposition so the process still dies.
volatile sig_atomic_t g_bracketed_paste_out_fd = -1;

extern "C" void restore_bracketed_paste_handler(int signal_number) {
    const int saved_errno = errno;
    const int out_fd = static_cast<int>(g_bracketed_paste_out_fd);
    if (out_fd >= 0) {
        const ssize_t ignored =
            ::write(out_fd, kBracketedPasteDisable.data(), kBracketedPasteDisable.size());
        (void)ignored;
        g_bracketed_paste_out_fd = -1;
    }
    struct sigaction default_action {};
    default_action.sa_handler = SIG_DFL;
    ::sigemptyset(&default_action.sa_mask);
    default_action.sa_flags = 0;
    ::sigaction(signal_number, &default_action, nullptr);
    ::kill(::getpid(), signal_number);
    errno = saved_errno;
}

// 66-D5 RAII: installed only while bracketed paste is active; restores the
// previous dispositions on every non-signal exit. Leaves FTXUI's SIGWINCH/SIGTSTP
// and its SIGINT/SIGTERM handlers untouched.
class BracketedPasteSignalGuard {
public:
    explicit BracketedPasteSignalGuard(bool active) {
        if (!active) {
            return;
        }
        for (std::size_t index = 0; index < kSignals.size(); ++index) {
            struct sigaction action {};
            action.sa_handler = restore_bracketed_paste_handler;
            ::sigemptyset(&action.sa_mask);
            action.sa_flags = 0;
            if (::sigaction(kSignals[index], &action, &saved_[index]) == 0) {
                installed_[index] = true;
            }
        }
        g_bracketed_paste_out_fd = STDOUT_FILENO;
    }
    ~BracketedPasteSignalGuard() {
        g_bracketed_paste_out_fd = -1;
        for (std::size_t index = 0; index < kSignals.size(); ++index) {
            if (installed_[index]) {
                ::sigaction(kSignals[index], &saved_[index], nullptr);
            }
        }
    }
    BracketedPasteSignalGuard(const BracketedPasteSignalGuard&) = delete;
    BracketedPasteSignalGuard& operator=(const BracketedPasteSignalGuard&) = delete;
    BracketedPasteSignalGuard(BracketedPasteSignalGuard&&) = delete;
    BracketedPasteSignalGuard& operator=(BracketedPasteSignalGuard&&) = delete;

private:
    static constexpr std::array<int, 2> kSignals{SIGHUP, SIGQUIT};
    std::array<struct sigaction, 2> saved_{};
    std::array<bool, 2>             installed_{};
};

// RB-18: order-independent identity of one daemon-set scan. The scanner fires
// every 2s; an unchanged set must not reach `on_scan` (which enqueues a UI
// action and therefore forces a full repaint). Compared on the scanner thread
// only.
std::vector<std::string> live_scan_key(const std::vector<SupervisorWorkspace>& live) {
    std::vector<std::string> key;
    key.reserve(live.size());
    for (const SupervisorWorkspace& workspace : live) {
        key.push_back(workspace.id.value + "\n" + workspace.boot_id + "\n" +
                      workspace.socket_path + "\n" + workspace.cwd + "\n" +
                      workspace.title);
    }
    std::sort(key.begin(), key.end());
    return key;
}

// RB-18: identity of the rendered catalog content, excluding the capture
// timestamp/generation. The catalog worker refreshes every 15s; a snapshot whose
// displayed content is unchanged must not reach the UI thread (and repaint) while
// the History overlay is closed. Compared on the worker thread only.
std::string catalog_key(const SessionCatalogSnapshot& snapshot) {
    std::string key = snapshot.complete ? "1" : "0";
    for (const WorkspaceHistory& workspace : snapshot.workspaces) {
        key += "\nW" + workspace.id.value + "|" + workspace.title + "|" +
               workspace.canonicalPath + "|" + (workspace.live ? "1" : "0") + "|" +
               (workspace.note.has_value() ? *workspace.note : std::string{});
        for (const SessionHistoryEntry& session : workspace.sessions) {
            key += "\nS" + session.id.value + "|" + session.title + "|" + session.kind +
                   "|" + session.model + "|" + std::to_string(session.createdAt) + "|" +
                   std::to_string(session.updatedAt) + "|" +
                   (session.parent.has_value() ? session.parent->value : std::string{}) +
                   "|";
            if (session.seedLength.has_value()) {
                key += std::to_string(*session.seedLength);
            }
        }
    }
    return key;
}

// 22 §5.1 (S3): one coalesced lazy-spawn request for the ensure worker.
struct EnsureRequest {
    WorkspaceId workspace;
    SessionId   resume;
};

DaemonStatus daemon_status_for(SupervisorLinkState state) {
    switch (state) {
        case SupervisorLinkState::Connecting:
            return DaemonStatus::Connecting;
        case SupervisorLinkState::Attached:
            return DaemonStatus::Attached;
        case SupervisorLinkState::Detached:
            return DaemonStatus::Detached;
        case SupervisorLinkState::Dead:
            return DaemonStatus::Dead;
    }
    return DaemonStatus::Connecting;
}

// 18 §4.3: the daemon's `context.show` reply is parsed into the agent snapshot
// value type; a malformed reply is surfaced as a UI-local note, never a crash.
bool parse_context_snapshot(const nlohmann::json& json, ContextSnapshot& out) {
    try {
        out = json.get<ContextSnapshot>();
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

protocol::PermissionAnswer wire_answer(payload::PermissionDecisionKind decision) {
    return decision == payload::PermissionDecisionKind::Deny ? protocol::PermissionAnswer::Deny
                                                             : protocol::PermissionAnswer::Allow;
}

payload::PermissionDecisionKind decision_kind(protocol::PermissionAnswer answer,
                                              protocol::PermissionScope scope) {
    if (answer == protocol::PermissionAnswer::Deny) {
        return payload::PermissionDecisionKind::Deny;
    }
    if (scope == protocol::PermissionScope::Always) {
        return payload::PermissionDecisionKind::AllowAlways;
    }
    return payload::PermissionDecisionKind::Allow;
}

protocol::PermissionScope wire_scope(GrantScope scope) {
    switch (scope) {
        case GrantScope::Once:
            return protocol::PermissionScope::Once;
        case GrantScope::Session:
            return protocol::PermissionScope::Session;
        case GrantScope::Always:
            return protocol::PermissionScope::Always;
        case GrantScope::Directory:
            return protocol::PermissionScope::Directory;
    }
    return protocol::PermissionScope::Once;
}

bool is_ctrl_home(const ftxui::Event& event) {
    return event.input() == "\x1b[1;5H" || event.input() == "\x1b[1;5~";
}

bool is_ctrl_end(const ftxui::Event& event) {
    return event.input() == "\x1b[1;5F" || event.input() == "\x1b[4;5~";
}

bool is_shift_up(const ftxui::Event& event) {
    return event.input() == "\x1b[1;2A";
}

bool is_shift_down(const ftxui::Event& event) {
    return event.input() == "\x1b[1;2B";
}

bool is_ctrl_up(const ftxui::Event& event) {
    return event == ftxui::Event::ArrowUpCtrl || event.input() == "\x1b[1;5A";
}

bool is_ctrl_down(const ftxui::Event& event) {
    return event == ftxui::Event::ArrowDownCtrl || event.input() == "\x1b[1;5B";
}

bool is_paste_key(const ftxui::Event& event) {
    // Ctrl+V and Shift+Insert are the common "paste" keys. Some terminals encode
    // Ctrl+Shift+V through the CSI-u keyboard protocol instead of handling it
    // themselves.
    return event == ftxui::Event::CtrlV || event.input() == "\x1b[2;2~" ||
           event.input() == "\x1b[118;6u" || event.input() == "\x1b[86;6u" ||
           event.input() == "\x1b[118;5u" || event.input() == "\x1b[86;5u";
}

bool is_copy_key(const ftxui::Event& event) {
    // Only the CSI-u forms of Ctrl+Shift+C reach the application; terminals
    // that intercept the chord copy their own selection instead.
    return event.input() == "\x1b[99;6u" || event.input() == "\x1b[67;6u";
}

// 60-D3: the xterm modifier encoding for Shift+PageUp/PageDown. FTXUI's parser
// passes the whole CSI through as `Event::Special`, so these are distinguishable
// from the unmodified `Event::PageUp`/`PageDown`.
bool is_shift_page_up(const ftxui::Event& event) {
    return event.input() == "\x1b[5;2~";
}

bool is_shift_page_down(const ftxui::Event& event) {
    return event.input() == "\x1b[6;2~";
}

struct ExportRequest {
    std::string path;
    bool        edit = false;
    std::string error;
};

ExportRequest parse_export_request(const std::string& args) {
    ExportRequest    request;
    std::istringstream stream(args);
    std::string        token;
    while (stream >> token) {
        if (token == "--edit" || token == "-e") {
            request.edit = true;
        } else if (!token.empty() && token.front() == '-') {
            if (request.error.empty()) {
                request.error = "unknown option: " + token;
            }
        } else if (request.path.empty()) {
            request.path = token;
        } else if (request.error.empty()) {
            request.error = "unexpected argument: " + token;
        }
    }
    return request;
}

std::optional<std::string> tty_name() {
    const char* name = ::ttyname(STDIN_FILENO);
    if (name == nullptr) {
        return std::nullopt;
    }
    return std::string{name};
}

std::string trim_command_arg(const std::string& value) {
    std::size_t begin = 0;
    while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) {
        --end;
    }
    return value.substr(begin, end - begin);
}

std::string collapse_to_single_line(std::string value) {
    for (char& character : value) {
        if (character == '\n' || character == '\r' || character == '\t') {
            character = ' ';
        }
    }
    return value;
}

std::string pad_field(const std::string& value, std::size_t width) {
    if (value.size() >= width) {
        return value;
    }
    return value + std::string(width - value.size(), ' ');
}

std::string join_json_strings(const nlohmann::json& array) {
    std::string joined;
    for (const auto& item : array) {
        if (!item.is_string()) {
            continue;
        }
        if (!joined.empty()) {
            joined += ", ";
        }
        joined += item.get<std::string>();
    }
    return joined;
}

std::string format_skills_listing(const nlohmann::json& result) {
    const nlohmann::json skills = result.value("skills", nlohmann::json::array());
    const nlohmann::json warnings = result.value("warnings", nlohmann::json::array());
    const std::string    note = result.value("note", std::string{});
    std::string          out;
    if (!note.empty()) {
        out += "note: " + note + "\n";
    }
    if (!skills.is_array() || skills.empty()) {
        out += "no skills found.\n";
        out += "add a skill at <workspace>/.ymh/skills/<name>/SKILL.md\n";
        out += "or at ~/.config/ymh/skills/<name>/SKILL.md (trusted).\n";
        out += "a skill file starts with '---', then 'name:' and 'description:'.\n";
    } else {
        out += "skills (" + std::to_string(skills.size()) + "):\n";
        for (const auto& skill : skills) {
            const std::string name = skill.value("name", std::string{});
            const std::string trust = skill.value("trust", std::string{});
            const std::string description =
                collapse_to_single_line(skill.value("description", std::string{}));
            const std::string argument_hint = skill.value("argument_hint", std::string{});
            const std::string tier = trust == "trusted" ? "[user]" : "[workspace]";
            out += "  " + pad_field(name, 18) + pad_field(tier, 13) + description;
            if (!argument_hint.empty()) {
                out += "  (args: " + argument_hint + ")";
            }
            out += "\n";
        }
        out += "skills are offered to the model automatically; detail with /skills --show <name>\n";
    }
    if (warnings.is_array() && !warnings.empty()) {
        out += std::to_string(warnings.size()) + " skills skipped:\n";
        for (const auto& warning : warnings) {
            out += "  " + warning.value("file", std::string{}) + ": " +
                   warning.value("reason", std::string{}) + "\n";
        }
    }
    return out;
}

std::string format_skill_detail(const nlohmann::json& result) {
    std::string out;
    out += "skill " + result.value("name", std::string{}) + "\n";
    out += "  trust:   " + result.value("trust", std::string{}) + "\n";
    out += "  source:  " + result.value("source", std::string{}) + "\n";
    out += "  version: " + std::to_string(result.value("version", 0)) + "\n";
    const std::string argument_hint = result.value("argument_hint", std::string{});
    if (!argument_hint.empty()) {
        out += "  argument-hint: " + argument_hint + "\n";
    }
    const nlohmann::json tags = result.value("tags", nlohmann::json::array());
    if (tags.is_array() && !tags.empty()) {
        out += "  tags:    " + join_json_strings(tags) + "\n";
    }
    const nlohmann::json tools = result.value("allowed_tools", nlohmann::json::array());
    if (tools.is_array() && !tools.empty()) {
        out += "  allowed-tools: " + join_json_strings(tools) + "\n";
    }
    out += "\n" + result.value("body", std::string{});
    return out;
}

struct AgentListEntry {
    std::string id;
    std::string display_name;
    bool        blank      = false;
    bool        can_select = false;
};

std::vector<AgentListEntry> parse_agent_entries(const nlohmann::json& result) {
    std::vector<AgentListEntry> entries;
    const nlohmann::json        agents = result.value("agents", nlohmann::json::array());
    if (!agents.is_array()) {
        return entries;
    }
    for (const nlohmann::json& agent : agents) {
        if (!agent.is_object()) {
            continue;
        }
        AgentListEntry entry;
        entry.id           = agent.value("id", std::string{});
        entry.display_name = agent.value("display_name", entry.id);
        entry.blank        = agent.value("blank", false);
        entry.can_select   = agent.value("can_select", false);
        if (!entry.id.empty()) {
            entries.push_back(std::move(entry));
        }
    }
    return entries;
}

bool bare_slash_prefix(const std::string& draft) {
    return !draft.empty() && draft.front() == '/' &&
           draft.find_first_of(" \t") == std::string::npos;
}

std::string next_agent_id(const std::vector<AgentListEntry>& entries, const std::string& base,
                          int delta) {
    if (entries.empty()) {
        return {};
    }
    const std::size_t count = entries.size();
    std::size_t       index = count;
    for (std::size_t i = 0; i < count; ++i) {
        if (entries[i].id == base) {
            index = i;
            break;
        }
    }
    if (index == count) {
        return delta < 0 ? entries.back().id : entries.front().id;
    }
    const std::size_t next = delta < 0 ? (index + count - 1) % count : (index + 1) % count;
    return entries[next].id;
}

// 79-D4: the picker excerpt = relative age + a bounded, newline-free preview.
std::string make_rewind_summary(std::int64_t started_at_ms, const std::string& prompt) {
    const std::int64_t now_ms = epoch_ms(std::chrono::system_clock::now());
    const std::int64_t age_s  = std::max<std::int64_t>(0, now_ms - started_at_ms) / 1000;
    std::string        age;
    if (age_s < 60) {
        age = std::to_string(age_s) + "s ago";
    } else if (age_s < 3600) {
        age = std::to_string(age_s / 60) + "m ago";
    } else if (age_s < 86400) {
        age = std::to_string(age_s / 3600) + "h ago";
    } else {
        age = std::to_string(age_s / 86400) + "d ago";
    }
    std::string preview = prompt;
    std::replace(preview.begin(), preview.end(), '\n', ' ');
    constexpr std::size_t kMaxPreview = 72;
    if (preview.size() > kMaxPreview) {
        preview = preview.substr(0, kMaxPreview - 3) + "...";
    }
    return age + " | " + preview;
}

// ---------------------------------------------------------------------------
// `/image` attachment staging.
// ---------------------------------------------------------------------------

// One source validated and encoded by `/image`, held until the session's next
// prompt folds it into a user `Message`.
struct StagedImage {
    std::string display;     // resolved path or URL as typed, shown in notices
    std::string media_type;  // e.g. "image/png"
    std::string data;        // provider-encoded base64 payload
    std::size_t bytes = 0;   // decoded image size, for the notice
};

// Strip one layer of matching quotes (`"`, `'` or a backtick) around a path.
std::string unquote_path(std::string value) {
    if (value.size() >= 2 && value.back() == value.front() &&
        (value.front() == '"' || value.front() == '\'' || value.front() == '`')) {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

// `/image` sources go through `load_image_source`, which strips quotes, expands
// `~/`, resolves relative paths against the workspace root, and accepts
// `file://` and http(s) URLs. Deliberately no local-only resolution here: the
// loader is the single place that decides what a source means.

// "812 B" / "12 KiB": the attachment notice never shows raw base64 sizes.
std::string format_image_size(std::size_t bytes) {
    if (bytes < 1024) {
        return std::to_string(bytes) + " B";
    }
    return std::to_string((bytes + 1023) / 1024) + " KiB";
}

class SupervisorApp final : public UiController {
public:
    explicit SupervisorApp(SupervisorRunOptions options)
        : options_(std::move(options)), adapter_(model_), registry_(CommandRegistry::builtin()) {
        model_.aggregate.flash.enabled = true;
        model_.onPromptHistoryAdded = [](const std::string& line) {
            persist_prompt_history_line(line);
        };
        model_.restorePromptHistory(load_prompt_history());
    }

    ~SupervisorApp() override {
        // `/image` URL fetches run on owned workers. Set the cancel flag first
        // (the loader polls it and libcurl aborts promptly), then join every
        // worker BEFORE any member teardown. A worker checks the flag after the
        // fetch and before `enqueue`, so it never touches `this` once the flag
        // is set, and `enqueue` itself is safe while we join (`action_mutex_`,
        // `actions_` and `screen_` are still alive).
        image_fetch_cancel_.store(true);
        for (std::thread& worker : image_fetches_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        image_fetches_.clear();
        // `!command` workers own a daemon-independent /bin/sh process. Cancel
        // first so the process group is signalled, then join before teardown.
        shell_cancel_.cancel();
        for (std::thread& worker : shell_workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        shell_workers_.clear();
        // 22 §4.2 (SW26, MEDIUM-2): stop+join the catalog worker first, before
        // any member teardown. Its sink calls `enqueue`, which locks
        // `action_mutex_` and reads `screen_`; letting it outlive them would be
        // a use-after-free.
        if (catalog_ != nullptr) {
            catalog_->stop();
        }
        // 22 §5.1 (SW24, H2): stop+join the spawn worker before any member
        // teardown. The worker checks `stop_requested()` before `enqueue`, so it
        // never touches `this` after the stop request.
        //
        // `request_stop()` must run under `ensure_mutex_`: the worker evaluates
        // its wait predicate (`stop_requested() || !ensure_requests_.empty()`)
        // while holding that mutex, so mutating `stop_requested()` outside it
        // races the predicate check. A notify that lands after the check but
        // before the block is lost and never re-sent, hanging `join()` forever.
        {
            std::lock_guard lock(ensure_mutex_);
            ensure_worker_.request_stop();
        }
        ensure_cv_.notify_all();
        if (ensure_worker_.joinable()) {
            ensure_worker_.join();
        }
        if (scanner_ != nullptr) {
            scanner_->stop();
        }
        if (presence_.has_value()) {
            presence_->deregister();
        }
        for (auto& [id, connection] : connections_) {
            (void)id;
            connection->stop();
        }
    }

    int run() {
        // 53-D1/53-D3: the eager-spawn failure notice and the resolved model
        // for the no-session fallback segment.
        if (options_.initial_notice.has_value()) {
            model_.pushNotice(*options_.initial_notice);
        }
        model_.resolved_model = display_model(resolve_model(options_.config));
        // 57-D5/57-D6: the effective root (the canonicalised `--workspace` root,
        // or the resumed session's workspace, per `cli.cpp`) pins the switcher's
        // first row. Deliberately not `getcwd()` (path-safety, `00` §18).
        model_.cwdWorkspacePath = options_.initial_workspace.string();
        for (const SupervisorWorkspace& workspace : options_.workspaces) {
            attach_workspace(workspace);
        }
        // 53-D1: the eager attach models the cwd workspace; the zero-workspace
        // branch survives only as the 53-F1 degraded fallback.
        if (!model_.workspaces.empty()) {
            model_.activeWorkspaceId = options_.workspaces.front().id;
            if (!options_.initial_workspace.empty()) {
                for (const auto& [id, spec] : specs_) {
                    if (spec.cwd == options_.initial_workspace.string()) {
                        model_.activeWorkspaceId = id;
                        break;
                    }
                }
            }
        }

        // 22 §6.1 (S4): seed the resume before the FTXUI loop drains any
        // `on_link_state(Attached)` action, so it is consumed by the shared S3
        // path (`on_link_state` -> `resume_after_attach`).
        if (options_.initial_resume.has_value()) {
            pending_resume_[options_.initial_resume->first] = options_.initial_resume->second;
        }

        register_presence();
        start_scanner();
        start_catalog();
        ensure_worker_ = std::jthread([this](std::stop_token stop) { ensure_worker_loop(stop); });
        return run_loop();
    }

    // Claude Code-style `!command` shell mode. The command runs in the TUI
    // process (outside the daemon tool sandbox, like Claude Code's user shell);
    // its bounded output is then handed to the agent as one prompt so it can
    // respond in the same turn.
    void submit_shell(const std::string& command) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        SessionUiState* state =
            workspace != nullptr ? model_.session(workspace->activeSessionId()) : nullptr;
        if (workspace == nullptr || state == nullptr) {
            push_notice("shell: no active session");
            model_.dirty.markAggregate();
            return;
        }
        const WorkspaceId id      = workspace->id;
        const SessionId   session = state->id;
        std::filesystem::path cwd;
        if (!workspace->cwd.empty()) {
            cwd = workspace->cwd;
        } else {
            std::error_code error;
            cwd = std::filesystem::current_path(error);
        }

        model_.appendPromptHistory(state->id, "!" + command);
        state->input.draft.clear();
        state->input.cursor = 0;
        state->input.saved_draft.clear();
        state->input.clear_paste_chips();
        state->command_hints.clear();
        state->mention_hints.clear();
        state->command_hint_selected = 0;
        state->mention_hint_selected = 0;
        model_.dirty.mark(session, UiDirtyFlag::Input);
        std::string notice = "shell (outside sandbox): running !";
        notice += command.size() > 60 ? command.substr(0, 60) + "..." : command;
        push_notice(std::move(notice));
        model_.dirty.markAggregate();

        shell_workers_.emplace_back(
            [this, id, session, command, cwd] {
                OutputRing   ring{64u * 1024u};
                RingOutputSink sink{ring};
                ProcessRequest request;
                request.executable = "/bin/sh";
                request.argv       = {"/bin/sh", "-lc", command};
                request.cwd        = cwd;
                request.timeout    = kUserShellTimeout;
                request.capture_stdout = true;
                request.capture_stderr = true;
                request.sink           = &sink;

                ProcessResult result;
                std::string   failure;
                try {
                    result = LocalProcessService{}.run(request, shell_cancel_.token()).get();
                } catch (const std::exception& error) {
                    failure = error.what();
                }
                if (shell_cancel_.cancelled()) {
                    return;
                }
                const std::string output = ring.tail(kUserShellOutputLimit);
                enqueue([this, id, session, command, failure = std::move(failure),
                         result, output = std::move(output)]() mutable {
                    if (model_.workspaces.count(id) == 0 ||
                        model_.session(session) == nullptr) {
                        return;
                    }
                    std::string prompt =
                        "The user ran this shell command in the TUI (outside the daemon "
                        "sandbox):\n! " +
                        command + "\n";
                    if (!failure.empty()) {
                        prompt += "Spawn/run error: " + failure + "\n";
                    } else if (result.timed_out) {
                        prompt += "Status: timed out\n";
                    } else if (result.signalled) {
                        prompt += "Status: killed by signal " +
                                  std::to_string(result.signal) + "\n";
                    } else {
                        prompt += "Exit: " + std::to_string(result.exit_code) + "\n";
                    }
                    prompt += "Output:\n";
                    prompt += output.empty() ? "(no output)" : output;
                    submit_to(id, std::string(protocol::method::kAgentPrompt),
                              nlohmann::json{{"session", session.value},
                                             {"message", std::move(prompt)}},
                              [this](SupervisorReply reply) {
                                  if (reply.ok) {
                                      return;
                                  }
                                  enqueue([this, error = reply.error] {
                                      push_notice("shell: " +
                                                  (error.empty()
                                                       ? std::string{"prompt failed"}
                                                       : error));
                                  });
                              });
                });
            });
    }

    void submit(const std::string& text) override {
        if (text.empty()) {
            return;
        }
        if (const std::optional<std::string> command = shell_command(text);
            command.has_value()) {
            submit_shell(*command);
            return;
        }
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr) {
            if (!model_.workspaces.empty()) {
                return;
            }
            // 49-D1: the first prompt with no workspace registers the cwd row,
            // queues the draft, and spawns the daemon. The workspace is modeled
            // and attached by `ensure_worker_loop` ONLY after the daemon
            // registers; this path must NOT call `attach_workspace` here (a
            // pre-spawn attach would poison `connections_`).
            SessionUiState* composer = &model_.pendingComposer;
            model_.appendPromptHistory(SessionId{}, text);
            composer->input.draft.clear();
            composer->input.cursor = 0;
            composer->input.saved_draft.clear();
            composer->input.clear_paste_chips();
            composer->command_hints.clear();
            composer->mention_hints.clear();
            composer->command_hint_selected = 0;
            composer->mention_hint_selected = 0;
            const std::optional<WorkspaceId> id =
                resolve_or_register_workspace(options_.initial_workspace);
            if (!id.has_value()) {
                push_notice("cannot create workspace: registry unavailable");
                return;
            }
            pending_creates_[*id] = text;
            ensure_workspace_running(*id, SessionId{});
            return;
        }
        SessionUiState* state = model_.session(workspace->activeSessionId());
        if (state != nullptr) {
            model_.appendPromptHistory(state->id, text);
            state->input.draft.clear();
            state->input.cursor = 0;
            state->input.saved_draft.clear();
            state->input.clear_paste_chips();
            state->command_hints.clear();
            state->mention_hints.clear();
            state->command_hint_selected = 0;
            state->mention_hint_selected = 0;
            model_.dirty.mark(workspace->activeSessionId(), UiDirtyFlag::Input);
        }
        const WorkspaceId workspace_id = workspace->id;
        if (workspace->activeSessionId().value.empty()) {
            create_session(workspace_id, text);
            return;
        }
        prompt(workspace_id, workspace->activeSessionId(), text);
    }

    void cancelActive() override {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            return;
        }
        ++agent_cancel_count_;
        nlohmann::json params{{"session", workspace->activeSessionId().value}};
        submit_to(workspace->id, std::string(protocol::method::kAgentCancel), std::move(params),
                  nullptr);
    }

    // 48-D2.4: opening any modal disarms a pending interrupt.
    void disarm_esc() {
        SessionUiState* state = active();
        if (state != nullptr && state->esc_arm == EscArm::Armed) {
            state->esc_arm = EscArm::Disarmed;
            state->esc_arm_opens_rewind = false;
            state->esc_armed_at.reset();
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
        }
    }

    void resolvePermission(const SessionId& session, const PermissionRequestId& request,
                           payload::PermissionDecisionKind decision, GrantScope scope) override {
        const WorkspaceId workspace = workspace_of(session);
        protocol::PermissionDecisionParams params;
        params.request_id = request.value;
        params.decision = wire_answer(decision);
        params.scope = wire_scope(scope);
        nlohmann::json body;
        protocol::to_json(body, params);
        submit_to(workspace, std::string(protocol::method::kPermissionDecide), std::move(body),
                  nullptr);
        adapter_.onPermissionResolved(session, request, decision);
    }

    void requestExit() override { begin_exit(/*allow_prompt=*/false); }

private:
    // 22 §10.1/§10.2: the additive test seam (`SupervisorHarnessImpl`) needs the
    // private spawn/catalog/eviction surface to make the deferred pinned tests
    // real; production never uses it.
    friend class SupervisorHarnessImpl;

    // RB-12: the composer/input state captured when a modal opens.
    struct ModalComposerSnapshot {
        SessionId                session;
        InputModel               input;
        std::vector<CommandHint> command_hints;
        std::size_t              command_hint_selected = 0;
    };

    // 16 §4.2 (16-D9). The supervisor stays registered until the user confirms:
    // query the orphaning set read-only, then either exit (empty set), auto-
    // confirm (--yes), or open the prompt. Ctrl+Q and `/exit` stay thin callers.
    void begin_exit(bool allow_prompt) {
        if (quit_.load() || model_.exitConfirm.open) {
            return;
        }
        disarm_esc();
        const std::vector<WorkspaceId> orphaning = compute_orphaning_set();
        if (orphaning.empty() || !allow_prompt || options_.no_prompt) {
            confirm_exit(orphaning);
            return;
        }
        open_exit_prompt(orphaning);
    }

    // 16 §4.1: a candidate is orphaned iff the daemon reports the caller as its
    // sole live supervisor, no `ymh run` holds it, and no other fresh owner row
    // exists. A daemon that does not answer within `ownership_query_timeout` is
    // skipped; its own watchdog is the backstop.
    std::vector<WorkspaceId> compute_orphaning_set() {
        std::vector<WorkspaceId> orphaning;
        for (auto& [id, connection] : connections_) {
            if (connection->state() != SupervisorLinkState::Attached) {
                continue;
            }
            const std::optional<protocol::OwnershipView> view =
                query_orphaning_view(*connection);
            if (view.has_value() && is_orphaning_view(*view)) {
                orphaning.push_back(id);
            }
        }
        return orphaning;
    }

    // 16 §4.1/O10. `other_fresh_owners` is the daemon's watchdog-cached snapshot,
    // refreshed every `kOwnerWatchdogInterval`, so a peer that just exited cleanly
    // can still be listed for up to one interval. When the live registry shows no
    // other fresh supervisor that cached row is a ghost: the daemon IS orphaned.
    // Re-query until the daemon's cache catches up, so the prompt opens AND the
    // daemon's own admission (§4.4) will accept the shutdown. A genuinely live (or
    // crashed, still-fresh) peer keeps `has_other_fresh_supervisor()` true and is
    // returned unchanged. Bounded by `ownership_query_timeout` + one watchdog tick.
    std::optional<protocol::OwnershipView> query_orphaning_view(SupervisorConnection& connection) {
        const auto deadline = std::chrono::steady_clock::now() +
                              options_.ownership_query_timeout + kOwnerWatchdogInterval +
                              kExitQueryMargin;
        while (true) {
            std::optional<protocol::OwnershipView> view = query_ownership(connection);
            if (!view.has_value() || !is_stale_owner_view(*view) ||
                has_other_fresh_supervisor()) {
                return view;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return view;
            }
            std::this_thread::sleep_for(kOwnershipRetryInterval);
        }
    }

    // The daemon counts only this supervisor's live connection but its cached
    // fresh-owner snapshot still lists someone else: either a ghost or a peer
    // whose row has not been reaped yet. The registry disambiguates.
    static bool is_stale_owner_view(const protocol::OwnershipView& view) noexcept {
        return view.live_supervisors == 1 && view.live_automation == 0 &&
               view.other_fresh_owners > 0;
    }

    bool has_other_fresh_supervisor() const {
        if (options_.registry == nullptr) {
            return true;
        }
        try {
            const std::int64_t now = epoch_ms(options_.wall_clock());
            const std::optional<SupervisorId> me{
                SupervisorId{options_.identity.client_instance.value}};
            return options_.registry->freshSupervisorCount(now, kOwnerLeaseTtl, me) > 0;
        } catch (const std::exception&) {
            return true;
        }
    }

    std::optional<protocol::OwnershipView> query_ownership(SupervisorConnection& connection) {
        struct State {
            std::mutex                              mutex;
            std::condition_variable                 cv;
            bool                                    done = false;
            std::optional<protocol::OwnershipView>  view;
        };
        auto state = std::make_shared<State>();
        connection.submit(
            std::string(protocol::method::kHostOwnership), nlohmann::json::object(),
            [state](SupervisorReply reply) {
                std::lock_guard lock(state->mutex);
                if (reply.ok) {
                    try {
                        protocol::OwnershipView parsed;
                        protocol::from_json(reply.result, parsed);
                        state->view = std::move(parsed);
                    } catch (const std::exception&) {
                    }
                }
                state->done = true;
                state->cv.notify_all();
            },
            options_.ownership_query_timeout);
        std::unique_lock lock(state->mutex);
        state->cv.wait_for(lock, options_.ownership_query_timeout + kExitQueryMargin,
                           [&state] { return state->done; });
        return state->view;
    }

    void open_exit_prompt(const std::vector<WorkspaceId>& orphaning) {
        model_.exitConfirm.open = true;
        model_.exitConfirm.orphaning = orphaning;
        model_.exitConfirm.sessions = count_sessions(orphaning);
        model_.exitConfirm.running = count_running(orphaning);
        model_.exitConfirm.selected = 0;
        // 81-D13: record the interrupted mode before raising the confirm so a
        // cancel returns to it (the dashboard's own double Ctrl+C).
        model_.exitConfirm.prev_mode = model_.mode;
        model_.mode = UiMode::ExitConfirm;
        model_.dirty.markAggregate();
    }

    int count_sessions(const std::vector<WorkspaceId>& orphaning) const {
        int total = 0;
        for (const WorkspaceId& workspace : orphaning) {
            const auto it = model_.workspaces.find(workspace);
            if (it != model_.workspaces.end()) {
                total += static_cast<int>(it->second.sessions.size());
            }
        }
        return total;
    }

    int count_running(const std::vector<WorkspaceId>& orphaning) const {
        int total = 0;
        for (const auto& [id, session] : model_.sessions) {
            (void)id;
            if (std::find(orphaning.begin(), orphaning.end(), session.workspace) ==
                orphaning.end()) {
                continue;
            }
            if (is_active_state(session.agent_state)) {
                ++total;
            }
        }
        return total;
    }

    // Cancel (n/N/Esc/Ctrl+C): no registry write, still registered, stay in the
    // TUI (16 §4.2). No path may leave a live supervisor deregistered.
    void cancel_exit() {
        // 81-D13: capture the interrupted mode before the state reset clobbers it.
        const UiMode prev = model_.exitConfirm.prev_mode;
        model_.exitConfirm = ExitConfirmState{};
        model_.mode = prev;
        model_.dirty.markAggregate();
    }

    // Confirm (y/Y/Enter on Terminate, or --yes). Pinned order: deregister, then
    // `host.shutdown{last_supervisor}` per orphaned daemon, then close (§4.3).
    void confirm_exit(std::vector<WorkspaceId> orphaning) {
        if (quit_.load()) {
            return;
        }
        model_.exitConfirm = ExitConfirmState{};
        if (presence_.has_value()) {
            presence_->deregister();
            presence_.reset();
        }
        teardown_daemons(orphaning);
        quit_.store(true);
        if (screen_ != nullptr) {
            screen_->Exit();
        }
    }

    // 16 §4.3 steps 2-3: send the typed `last_supervisor` shutdown to each
    // orphaned daemon, then wait for each to close, all bounded by one
    // `teardown_grace`. On expiry the socket is closed anyway (never SIGKILL).
    void teardown_daemons(const std::vector<WorkspaceId>& orphaning) {
        const auto deadline = std::chrono::steady_clock::now() + options_.teardown_grace;
        struct State {
            std::mutex              mutex;
            std::condition_variable cv;
            std::size_t             pending = 0;
        };
        auto state = std::make_shared<State>();
        for (const WorkspaceId& workspace : orphaning) {
            const auto it = connections_.find(workspace);
            if (it == connections_.end()) {
                continue;
            }
            {
                std::lock_guard lock(state->mutex);
                ++state->pending;
            }
            it->second->submit(
                std::string(protocol::method::kHostShutdown),
                nlohmann::json{{"reason", "last_supervisor"}},
                [state](SupervisorReply) {
                    std::lock_guard lock(state->mutex);
                    if (state->pending > 0) {
                        --state->pending;
                    }
                    state->cv.notify_all();
                },
                options_.teardown_grace);
        }
        {
            std::unique_lock lock(state->mutex);
            state->cv.wait_for(lock, options_.teardown_grace + kExitQueryMargin,
                               [&state] { return state->pending == 0; });
        }
        for (const WorkspaceId& workspace : orphaning) {
            const auto it = connections_.find(workspace);
            if (it == connections_.end()) {
                continue;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::milliseconds::zero()) {
                break;
            }
            static_cast<void>(it->second->waitUntil(
                [&it] {
                    const SupervisorLinkState link = it->second->state();
                    return link == SupervisorLinkState::Dead ||
                           link == SupervisorLinkState::Detached;
                },
                remaining));
        }
    }

    bool handle_exit_confirm(const ftxui::Event& event) {
        if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlC) {
            cancel_exit();
            return true;
        }
        if (event == ftxui::Event::ArrowLeft || event == ftxui::Event::ArrowRight ||
            event == ftxui::Event::ArrowUp || event == ftxui::Event::ArrowDown ||
            event == ftxui::Event::Tab) {
            model_.exitConfirm.selected = model_.exitConfirm.selected == 0 ? 1 : 0;
            return true;
        }
        if (event == ftxui::Event::Return) {
            if (model_.exitConfirm.selected == 0) {
                confirm_exit(model_.exitConfirm.orphaning);
            } else {
                cancel_exit();
            }
            return true;
        }
        if (event.is_character()) {
            const std::string character = event.character();
            if (character == "y" || character == "Y") {
                confirm_exit(model_.exitConfirm.orphaning);
            } else if (character == "n" || character == "N") {
                cancel_exit();
            }
        }
        return true;
    }

    void enqueue(std::function<void()> action) {
        {
            const std::lock_guard lock(action_mutex_);
            actions_.push_back(std::move(action));
        }
        if (screen_ != nullptr) {
            screen_->PostEvent(ftxui::Event::Custom);
        }
    }

    void attach_workspace(const SupervisorWorkspace& spec) {
        const auto existing_spec = specs_.find(spec.id);
        const auto existing_conn = connections_.find(spec.id);
        const bool generation_changed =
            existing_spec != specs_.end() &&
            (existing_spec->second.boot_id != spec.boot_id ||
             existing_spec->second.socket_path != spec.socket_path);
        if (existing_conn != connections_.end()) {
            if (!generation_changed) {
                return;
            }
            // An upgrade/restart replaced the daemon: the old boot nonce and
            // socket cannot attach again. Drop the old pump and build a new
            // connection against the refreshed registry row.
            existing_conn->second->stop();
            connections_.erase(existing_conn);
        }
        specs_[spec.id] = spec;
        if (model_.workspaces.count(spec.id) == 0) {
            WorkspaceModel model;
            model.id = spec.id;
            model.title = spec.title;
            model.cwd = spec.cwd;
            model.boot_id = spec.boot_id;
            model.daemonStatus = DaemonStatus::Connecting;
            model.live = false;
            model_.workspaces.emplace(spec.id, std::move(model));
            model_.dirty.markAggregate();
        } else {
            WorkspaceModel& model = model_.workspaces.at(spec.id);
            model.boot_id        = spec.boot_id;
            model.daemonStatus   = DaemonStatus::Connecting;
        }

        SupervisorConnectionConfig config;
        config.socket_path = spec.socket_path;
        config.workspace = spec.id;
        config.expected_boot_id = spec.boot_id;
        config.client_instance = options_.identity.client_instance;
        config.role = options_.identity.role;
        config.profile = protocol::profile_for_role(options_.identity.role);
        config.config_digest = config_fingerprint(
            options_.global_config_path.empty() ? default_global_config_path()
                                                : options_.global_config_path,
            workspace_config_path(spec.cwd));

        SupervisorSink sink;
        const WorkspaceId workspace_id = spec.id;
        sink.on_envelope = [this, workspace_id](
                               const protocol::SessionEnvelope& envelope, bool replay,
                               std::optional<protocol::EventCursor> cursor) {
            enqueue([this, workspace_id, envelope, replay, cursor] {
                handle_sink_envelope(workspace_id, envelope, replay, cursor);
            });
        };
        sink.on_permission = [this, workspace_id](const protocol::PermissionRequest& request) {
            enqueue([this, workspace_id, request] {
                adapter_.onPermissionRequest(workspace_id, request);
            });
        };
        // 95-D5: a `permission.resolved` broadcast from another UI closes the
        // matching dialog (95-D6) and keeps agent state truthful (95-D6b).
        sink.on_permission_resolved =
            [this](const protocol::PermissionResolvedNotice& notice) {
                enqueue([this, notice] {
                    adapter_.onPermissionResolved(
                        notice.session, PermissionRequestId{notice.request_id},
                        decision_kind(notice.decision, notice.scope));
                });
            };
        sink.on_notice = [this, workspace_id](const protocol::HostNotice& notice) {
            enqueue([this, workspace_id, notice] {
                handle_sink_notice(workspace_id, notice);
            });
        };
        sink.on_state = [this, workspace_id](SupervisorLinkState state, std::string detail) {
            on_link_state(workspace_id, state, std::move(detail));
        };
        // 58-E29/58-I20: a child's subscribe failed (unknown session / limit).
        sink.on_subscribe_error = [this](const SessionId& session, const std::string& detail) {
            enqueue([this, session, detail] { handle_subscribe_error(session, detail); });
        };

        auto connection =
            std::make_unique<SupervisorConnection>(std::move(config), std::move(sink));
        connection->start();
        connections_.emplace(spec.id, std::move(connection));
    }

    void register_presence() {
        if (options_.registry == nullptr) {
            return;
        }
        SupervisorPresence::Options presence_options;
        presence_options.wall_clock = options_.wall_clock;
        presence_options.tty = tty_name();
        try {
            presence_ = SupervisorPresence::registerSelf(
                *options_.registry, SupervisorId{options_.identity.client_instance.value},
                std::move(presence_options));
        } catch (const std::exception&) {
        }
    }

    void start_scanner() {
        if (options_.registry == nullptr ||
            options_.scan_interval <= std::chrono::milliseconds::zero()) {
            return;
        }
        auto last_scan = std::make_shared<std::vector<std::string>>();
        scanner_ = std::make_unique<DaemonSetScanner>(
            *options_.registry, options_.scan_interval,
            [this, last_scan](std::vector<SupervisorWorkspace> live) {
                std::vector<std::string> key = live_scan_key(live);
                if (key == *last_scan) {
                    return;
                }
                on_scan(std::move(live));
                *last_scan = std::move(key);
            });
        scanner_->start();
    }

    // 22 §4.2 (S2): one owned worker reads every registered workspace's
    // `sessions.db` and posts immutable snapshots back to the UI thread through
    // `enqueue`. Requires a registry; without one `/resume` has no source.
    void start_catalog() {
        if (options_.registry == nullptr) {
            return;
        }
        auto last_key = std::make_shared<std::string>();
        catalog_ = std::make_unique<SessionCatalogReader>(
            *options_.registry,
            [this, last_key](SessionCatalogSnapshot snapshot) {
                std::string key = catalog_key(snapshot);
                if (key == *last_key && !catalog_visible_.load()) {
                    return;
                }
                enqueue([this, snapshot = std::move(snapshot)]() mutable {
                    on_catalog_snapshot(std::move(snapshot));
                });
                *last_key = std::move(key);
            },
            options_.catalog_refresh_interval);
        catalog_->start();
    }

    // 22 §4.6 (S2): UI thread. Store the snapshot and rebuild the History
    // overlay in place when it is open, preserving `filter`/`collapsed` and
    // never closing the overlay (LOW-3). A stale snapshot is displayed as-is
    // until a newer one arrives.
    void on_catalog_snapshot(SessionCatalogSnapshot snapshot) {
        if (model_.catalog.loaded && snapshot.generation < model_.catalog.generation) {
            return;
        }
        model_.catalog.workspaces = std::move(snapshot.workspaces);
        model_.catalog.loaded = true;
        model_.catalog.complete = snapshot.complete;
        model_.catalog.nowMs = epoch_ms(options_.wall_clock());
        model_.catalog.generation = snapshot.generation;
        if (model_.mode == UiMode::Switcher &&
            model_.switcher.source == SwitcherSource::History) {
            model_.switcher.openHistory(model_);
        } else if (model_.mode == UiMode::Switcher &&
                   model_.switcher.source == SwitcherSource::Live) {
            resnapshot_switcher();
        }
        // 81-D12: refresh an open dashboard on every delivery, including while an
        // overlay is raised over it (`dashboard.open`, not `mode`). The Live
        // projection is re-run first so catalog-membership changes are visible;
        // `rebuild` then preserves the cursor.
        if (model_.dashboard.open) {
            refresh_dashboard();
        }
        model_.dirty.markAggregate();
    }

    // 22 §4.3 (S2): `/resume` opens the History source and requests an
    // immediate rebuild. The loading placeholder shows until the first snapshot.
    void open_sessions() {
        model_.switcher.filter.reset();
        model_.switcher.source = SwitcherSource::History;
        model_.switcher.openHistory(model_);
        model_.mode = UiMode::Switcher;
        catalog_visible_.store(true);
        model_.dirty.markAggregate();
        if (catalog_ != nullptr) {
            catalog_->refreshNow();
        }
    }

    // The shared type-to-search state for /resume and the dashboard. The filter
    // lives in the switcher model; re-running the projection applies it without
    // a second matcher.
    void refresh_filter_view() {
        if (model_.mode == UiMode::Switcher) {
            if (model_.switcher.source == SwitcherSource::History) {
                model_.switcher.openHistory(model_);
            } else if (model_.switcher.source == SwitcherSource::Live) {
                model_.switcher.open(model_);
            }
        }
        if (model_.dashboard.open) {
            refresh_dashboard();
        }
        model_.dirty.markAggregate();
    }

    void append_filter_character(const std::string& character) {
        if (character == "j" || character == "k" || character == " ") {
            if (!model_.switcher.filter.has_value()) {
                return;
            }
        }
        if (!model_.switcher.filter.has_value()) {
            model_.switcher.filter = character == "/" ? std::string{} : character;
        } else {
            model_.switcher.filter->append(character);
        }
        refresh_filter_view();
    }

    void backspace_filter() {
        if (!model_.switcher.filter.has_value()) {
            return;
        }
        if (!model_.switcher.filter->empty()) {
            model_.switcher.filter->pop_back();
        }
        refresh_filter_view();
    }

    // Esc clears an active search first; the caller closes the surface when no
    // filter is active.
    bool clear_filter_or_false() {
        if (!model_.switcher.filter.has_value()) {
            return false;
        }
        model_.switcher.filter.reset();
        refresh_filter_view();
        return true;
    }

    void push_notice(std::string text) { model_.pushNotice(std::move(text)); }

    // 58-A5: the only connection resolver. A missing entry is normal, not an
    // error (eviction erases the connection before the model cleanup runs).
    SupervisorConnection* connection_for(const WorkspaceId& ws) {
        const auto it = connections_.find(ws);
        return it == connections_.end() ? nullptr : it->second.get();
    }

    SessionUiState* viewed() { return model_.viewedSession(); }

    // 58-A5/58-I22: the only place that tracks/untracks view children. Derives
    // the tracked map from `subagent_path`; untracks + forgets + erases every
    // child that left it, and tracks every child that entered it. Idempotent,
    // and safe on a workspace whose connection is already gone (E37).
    void sync_subagent_subscriptions() {
        const std::set<SessionId> keep(model_.subagent_path.begin(), model_.subagent_path.end());
        for (auto it = viewed_children_.begin(); it != viewed_children_.end();) {
            const SessionId id = it->first;
            if (keep.count(id) == 0) {
                const WorkspaceId child_ws = it->second;   // recorded at track time
                model_.disarm(id);
                if (SupervisorConnection* connection = connection_for(child_ws);
                    connection != nullptr) {
                    connection->untrack(id);
                }
                adapter_.forget_session(id);
                model_.eraseSession(child_ws, id);
                daemon_turn_status_.erase(id);
                model_.dirty.markAggregate();
                it = viewed_children_.erase(it);
            } else {
                ++it;
            }
        }
        for (const SessionId& id : model_.subagent_path) {
            const WorkspaceId child_ws = model_.activeWorkspaceId;
            viewed_children_.insert_or_assign(id, child_ws);
            if (SupervisorConnection* connection = connection_for(child_ws);
                connection != nullptr) {
                connection->track(id);
            }
        }
    }

    // 58-E14: materialize the child (no cell) before tracking it; never a
    // `focusSessionIn` (58-I1).
    void enter_subagent(const SessionId& id) {
        const WorkspaceId ws = model_.activeWorkspaceId;
        SessionUiState& state = model_.ensureSubagentState(ws, id);
        state.subagent = true;
        model_.subagent_path.push_back(id);
        model_.dirty.markAggregate();
        sync_subagent_subscriptions();
    }

    // 58-E15: the pop precedes every erase (58-I25); sync does the release.
    void return_subagent() {
        if (model_.subagent_path.empty()) {
            return;
        }
        model_.subagent_path.pop_back();
        model_.dirty.markAggregate();
        sync_subagent_subscriptions();
    }

    // 58-E16: pop every id whose state is gone (closed/deleted/evicted), then
    // release the dropped children.
    void reconcile_subagent_path() {
        while (!model_.subagent_path.empty() &&
               model_.session(model_.subagent_path.back()) == nullptr) {
            model_.subagent_path.pop_back();
        }
        model_.dirty.markAggregate();
        sync_subagent_subscriptions();
    }

    void reconcile_subagent_path_for(const SessionId& id, const std::string& reason) {
        if (std::find(model_.subagent_path.begin(), model_.subagent_path.end(), id) ==
            model_.subagent_path.end()) {
            return;
        }
        reconcile_subagent_path();
        push_notice("subagent session " + reason + " — returned to main");
    }

    // 58-E13: open the picker at the current view level.
    void open_subagents() {
        SessionUiState* v = model_.viewedSession();
        if (v == nullptr) {
            push_notice("no session to show subagents for");
            return;
        }
        model_.switcher.source = SwitcherSource::Subagents;
        model_.switcher.openSubagents(model_);
        model_.mode = UiMode::Switcher;
        model_.dirty.markAggregate();
    }

    // 58-I20/E29: a child's subscribe failed; reconcile and surface the notice.
    void handle_subscribe_error(const SessionId& session, const std::string& detail) {
        if (std::find(model_.subagent_path.begin(), model_.subagent_path.end(), session) ==
            model_.subagent_path.end()) {
            return;
        }
        if (const auto tracked = viewed_children_.find(session);
            tracked != viewed_children_.end()) {
            model_.eraseSession(tracked->second, session);
            daemon_turn_status_.erase(session);
        }
        reconcile_subagent_path();
        push_notice("subagent unavailable: " + detail);
    }

    // 49-D5.1: a workspace's session membership is "unknown" while the catalog
    // is not loaded, when the workspace is absent from the snapshot, or when its
    // read failed (`note`). The fallback is conservative: an unknown membership
    // counts as a target so the notice is never falsely shown (45-D3).
    [[nodiscard]] bool catalog_membership_unknown(const WorkspaceId& workspace) const {
        if (!model_.catalog.loaded || model_.catalog.generation == 0) {
            return true;
        }
        for (const WorkspaceHistory& history : model_.catalog.workspaces) {
            if (history.id == workspace) {
                return history.note.has_value();
            }
        }
        return true;
    }

    [[nodiscard]] bool has_visible_leaf(const WorkspaceId& workspace) const {
        const auto it = model_.workspaces.find(workspace);
        if (it == model_.workspaces.end()) {
            return false;
        }
        for (const SessionCell& cell : it->second.sessions) {
            if (model_.catalog_has_session(workspace, cell.id)) {
                return true;
            }
        }
        return false;
    }

    // 81-D4: opens the full-screen dashboard (the renamed openSwitcher). The
    // empty-target Notice branch is gone: the dashboard always opens and renders
    // its own inline empty state (81-D9).
    void open_dashboard() {
        disarm_esc();
        model_.switcher.filter.reset();
        model_.openDashboard();
        model_.dirty.markAggregate();
    }

    // 81-D8/81-D13: closes the dashboard and reconciles the modal composer
    // snapshot (RB-12). `closeDashboard` restores `dashboard.prev_mode`.
    void close_dashboard() {
        model_.closeDashboard();
        catalog_visible_.store(false);
        model_.dirty.markAggregate();
    }

    void disarm_dashboard_exit() {
        model_.dashboard.exit_arm = EscArm::Disarmed;
        model_.dashboard.exit_armed_at.reset();
    }

    // 81-D8.1: Enter/Right attach focus-only (never `session.activate`), then
    // close. A non-session/no-row cursor just closes.
    void attach_dashboard_row() {
        const DashboardModel& dashboard = model_.dashboard;
        if (dashboard.cursor < dashboard.rows.size()) {
            const DashboardRow& row = dashboard.rows[dashboard.cursor];
            model_.focusSessionIn(row.workspace, row.session);
            model_.focusWorkspace(row.workspace);
            sync_subagent_subscriptions();
        }
        close_dashboard();
    }

    // 81-D8: the dashboard consumes every key while it is the top focus owner.
    // The double Ctrl+C exit arm reuses `kEscArmTimeout` (81-D8.2); any other
    // key, cursor move, close, or the timeout disarms (81-I13).
    bool handle_dashboard(const ftxui::Event& event) {
        DashboardModel&    dashboard = model_.dashboard;
        const auto         now = std::chrono::steady_clock::now();
        if (dashboard.exit_arm == EscArm::Armed && dashboard.exit_armed_at.has_value() &&
            now - *dashboard.exit_armed_at >= kEscArmTimeout) {
            disarm_dashboard_exit();
        }
        if (dashboard.stop_arm == EscArm::Armed && dashboard.stop_armed_at.has_value() &&
            now - *dashboard.stop_armed_at >= kEscArmTimeout) {
            dashboard.disarm_stop();
        }
        if (event != ftxui::Event::CtrlC && dashboard.exit_arm == EscArm::Armed) {
            disarm_dashboard_exit();
            model_.dirty.markAggregate();
        }
        if (event == ftxui::Event::CtrlD) {
            // Claude Code-style agent view: Ctrl+D stops the selected row's
            // workspace daemon. Stored sessions stay on disk for /resume.
            return handle_dashboard_stop();
        }
        // Any other key disarms a pending delete, exactly like the popup.
        if (dashboard.stop_arm == EscArm::Armed) {
            dashboard.disarm_stop();
        }
        if (event == ftxui::Event::Escape) {
            if (clear_filter_or_false()) {
                return true;
            }
            close_dashboard();
            return true;
        }
        if (event == ftxui::Event::Backspace) {
            backspace_filter();
            return true;
        }
        if (event == ftxui::Event::CtrlC) {
            if (dashboard.exit_arm == EscArm::Armed) {
                disarm_dashboard_exit();
                model_.dirty.markAggregate();
                begin_exit(/*allow_prompt=*/true);
                return true;
            }
            dashboard.exit_arm = EscArm::Armed;
            dashboard.exit_armed_at = now;
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::Return || event == ftxui::Event::ArrowRight) {
            attach_dashboard_row();
            return true;
        }
        const bool filtering = model_.switcher.filter.has_value();
        if (event == ftxui::Event::ArrowUp ||
            (!filtering && event.is_character() && event.character() == "k")) {
            disarm_dashboard_exit();
            dashboard.moveUp();
        } else if (event == ftxui::Event::ArrowDown ||
                   (!filtering && event.is_character() && event.character() == "j")) {
            disarm_dashboard_exit();
            dashboard.moveDown();
        } else if (event == ftxui::Event::PageUp) {
            disarm_dashboard_exit();
            dashboard.pageUp();
        } else if (event == ftxui::Event::PageDown) {
            disarm_dashboard_exit();
            dashboard.pageDown();
        } else if (event == ftxui::Event::Home) {
            disarm_dashboard_exit();
            dashboard.moveHome();
        } else if (event == ftxui::Event::End) {
            disarm_dashboard_exit();
            dashboard.moveEnd();
        } else if (event == ftxui::Event::Tab) {
            disarm_dashboard_exit();
            dashboard.toggle_collapse();
        } else if (event.is_character()) {
            disarm_dashboard_exit();
            append_filter_character(event.character());
        } else {
            // 57-I10 parity: Ctrl+Q (and every other key) is a consumed no-op.
            disarm_dashboard_exit();
        }
        model_.dirty.markAggregate();
        return true;
    }

    // The dashboard's Ctrl+D stops a daemon, not a session: the first press
    // arms the highlighted row's workspace, and a second press on the same row
    // within `kEscArmTimeout` sends an owner-bypassing `host.shutdown` with
    // `daemon_stop`. Sessions remain in the store and therefore in /resume.
    bool handle_dashboard_stop() {
        DashboardModel& dashboard = model_.dashboard;
        if (dashboard.cursor >= dashboard.rows.size()) {
            return true;
        }
        const DashboardRow& row = dashboard.rows[dashboard.cursor];
        const SwitcherCursor target{row.workspace, row.session};
        const auto           now = std::chrono::steady_clock::now();
        const bool           expired =
            dashboard.stop_armed_at.has_value() &&
            now - *dashboard.stop_armed_at >= kEscArmTimeout;
        if (dashboard.stop_arm == EscArm::Armed && !expired &&
            dashboard.stop_target.has_value() && *dashboard.stop_target == target) {
            dashboard.disarm_stop();
            stop_workspace_daemon(target.workspace);
            model_.dirty.markAggregate();
            return true;
        }
        dashboard.stop_arm      = EscArm::Armed;
        dashboard.stop_armed_at = now;
        dashboard.stop_target   = target;
        model_.dirty.markAggregate();
        return true;
    }

    void stop_workspace_daemon(const WorkspaceId& workspace) {
        if (!workspace_has_live_daemon(workspace)) {
            push_notice("workspace not running: " + workspace_label(workspace));
            return;
        }
        explicitly_stopped_.insert(workspace);
        push_notice("stopping " + workspace_label(workspace));
        model_.dirty.markAggregate();
        submit_to(workspace, std::string(protocol::method::kHostShutdown),
                  nlohmann::json{{"reason", "daemon_stop"}},
                  [this, workspace](SupervisorReply reply) {
                      enqueue([this, workspace, reply = std::move(reply)]() {
                          if (!reply.ok) {
                              explicitly_stopped_.erase(workspace);
                              push_notice("stop failed: " +
                                          (reply.error.empty() ? std::string{"request failed"}
                                                               : reply.error));
                              model_.dirty.markAggregate();
                              return;
                          }
                          push_notice("stopped " + workspace_label(workspace));
                          model_.dirty.markAggregate();
                      });
                  });
    }

    // 53-D4: the current status-line model value (the active session's display
    // model, else the resolved fallback).
    std::string current_model_display() const {
        const auto workspace = model_.workspaces.find(model_.activeWorkspaceId);
        if (workspace != model_.workspaces.end() &&
            !workspace->second.activeSessionId().value.empty()) {
            const auto session = model_.sessions.find(workspace->second.activeSessionId());
            if (session != model_.sessions.end() && !session->second.status.model.empty()) {
                return session->second.status.model;
            }
        }
        return model_.resolved_model;
    }

    // 53-D4: a valid argument is an `llm.models` name, or a literal wire id the
    // daemon catalog can resolve (any entry's `model`, or the effective default).
    [[nodiscard]] bool model_argument_known(const std::string& value) const {
        if (value.empty()) {
            return false;
        }
        if (options_.config.llm.models.find(value) != options_.config.llm.models.end()) {
            return true;
        }
        if (resolve_model(options_.config).model_id == value) {
            return true;
        }
        for (const auto& [name, settings] : options_.config.llm.models) {
            (void)name;
            if (settings.model == value) {
                return true;
            }
        }
        return false;
    }

    void open_model_picker() {
        disarm_esc();
        model_.model_picker.open(options_.config, current_model_display());
        model_.mode = UiMode::ModelPicker;
        model_.dirty.markAggregate();
    }

    // 53-D4/D5: validates and applies a model argument. No live session sets the
    // preference for the next create; a live session issues `session.set_model`.
    void apply_model(const std::string& name_or_id) {
        if (!model_argument_known(name_or_id)) {
            if (SessionUiState* state = active(); state != nullptr) {
                append_system_entry(model_, *state,
                                    "unknown model: " + name_or_id + " (see /model)");
            } else {
                model_.pushNotice("unknown model: " + name_or_id + " (see /model)");
            }
            return;
        }
        WorkspaceModel* workspace = model_.activeWorkspace();
        SessionUiState* state     = active();
        if (workspace == nullptr || state == nullptr) {
            // 53-D8: no live session => the next `session.create` uses this.
            preferred_model_      = name_or_id;
            model_.resolved_model = options_.config.llm.models.count(name_or_id) != 0
                                        ? name_or_id
                                        : display_model(options_.config, name_or_id);
            model_.pushNotice("model preference set to " + model_.resolved_model);
            return;
        }
        if (session_read_only(*workspace, state->id)) {
            append_system_entry(
                model_, *state,
                "model: session is read-only (activate its workspace to switch)");
            return;
        }
        submit_set_model(workspace->id, state->id, name_or_id);
    }

    [[nodiscard]] static bool session_read_only(const WorkspaceModel& workspace,
                                                const SessionId& session) {
        for (const SessionCell& cell : workspace.sessions) {
            if (cell.id == session) {
                return cell.readOnly;
            }
        }
        return false;
    }

    // 53-D5: the `session.set_model` RPC. The supervisor never writes
    // `sessions.db`; the durable event (or this reply) is the source of truth.
    void submit_set_model(const WorkspaceId& workspace, const SessionId& session,
                          const std::string& name_or_id) {
        submit_to(workspace, std::string(protocol::method::kSessionSetModel),
                  nlohmann::json{{"session", session.value}, {"model", name_or_id}},
                  [this, workspace, session](SupervisorReply reply) {
                      enqueue([this, workspace, session, reply = std::move(reply)]() mutable {
                          if (model_.workspaces.count(workspace) == 0) {
                              return;
                          }
                          SessionUiState* state = model_.session(session);
                          if (state == nullptr) {
                              return;
                          }
                          if (!reply.ok) {
                              append_system_entry(
                                  model_, *state,
                                  "model: " + (reply.error.empty() ? std::string{"request failed"}
                                                                   : reply.error));
                              return;
                          }
                          const std::string model_name =
                              reply.result.value("model_name", std::string{});
                          const std::string model = reply.result.value("model", std::string{});
                          state->status.model = model_name.empty() ? model : model_name;
                          model_.resolved_model = state->status.model;
                          model_.dirty.mark(session, UiDirtyFlag::Status);
                          if (reply.result.value("pending", false)) {
                              model_.pushNotice("model change queued");
                              model_.dirty.markAggregate();
                          }
                      });
                  });
    }

    // 53-D4/I10: arrows/`j`/`k` wrap; Enter applies; Esc/Ctrl+C dismiss; Tab and
    // every other key are swallowed.
    bool handle_model_picker(const ftxui::Event& event) {
        if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlC) {
            model_.model_picker.close();
            model_.mode = UiMode::Conversation;
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::ArrowDown || (event.is_character() && event.character() == "j")) {
            model_.model_picker.moveDown();
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::ArrowUp || (event.is_character() && event.character() == "k")) {
            model_.model_picker.moveUp();
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::Return) {
            std::string target;
            if (model_.model_picker.selected < model_.model_picker.rows.size()) {
                const ModelPickerRow row = model_.model_picker.rows[model_.model_picker.selected];
                target = row.name.empty() ? row.model_id : row.name;
            }
            model_.model_picker.close();
            model_.mode = UiMode::Conversation;
            model_.dirty.markAggregate();
            if (!target.empty()) {
                apply_model(target);
            }
            return true;
        }
        return true;
    }

    // 22 §3.3: the switcher overlay is a snapshot. Rebuild it in place (not via
    // `open_dashboard()`, so `mode`/`source` survive) whenever the live set
    // changes while a Live-source switcher is open.
    // 81-D12: re-run the Live projection for the dashboard, then rebuild rows in
    // place. Split from `dashboard.rebuild` so the projection sees catalog/live
    // changes; `rebuild` preserves the cursor (81-D2).
    void refresh_dashboard() {
        model_.switcher.openLive(model_, /*include_focused=*/true);
        model_.dashboard.rebuild(model_);
    }

    void resnapshot_switcher() {
        if (model_.mode == UiMode::Switcher &&
            model_.switcher.source == SwitcherSource::Live) {
            model_.switcher.open(model_);
        }
        // 81-D12: a live-set change re-projects an open dashboard in place,
        // preserving the cursor; `dashboard.open` (not `mode`) so it also
        // refreshes under a raised overlay.
        if (model_.dashboard.open) {
            refresh_dashboard();
        }
    }

    // 22 §5.1 (S3, H1/SW23): failure notices never inject a workspace. A modeled
    // session reuses the ErrorOccurred path (a Role::System entry); an unmodeled
    // one (the primary S3 case) goes to the workspace-independent notice ring.
    void surface_notice(const WorkspaceId& workspace, const SessionId& session,
                        std::string text) {
        (void)workspace;
        text = redact_secrets(text);
        if (model_.sessions.count(session) != 0) {
            model_.apply(UiEvent{ErrorOccurred{session, std::move(text)}});
            return;
        }
        model_.pushNotice(std::move(text));
    }

    // 22 §5.1 (S3, SW12): called on the UI thread. Records the last selection for
    // the workspace and queues a coalesced spawn request for the owned worker;
    // `ensureRunning` blocks and must never run here.
    void ensure_workspace_running(const WorkspaceId& workspace, const SessionId& resume) {
        // Any explicit user request to start work clears a previous Ctrl+D
        // stop; the watchdog below then stops suppressing auto-respawn.
        explicitly_stopped_.erase(workspace);
        ++ensure_call_counts_[workspace];
        if (options_.lifecycle == nullptr) {
            surface_notice(workspace, resume, "cannot start workspace");
            return;
        }
        // Empty `resume` is "ensure running only": do not record it, or the
        // `Attached` consumer would submit a `session.resume` with an empty id
        // (which the daemon reports as a store failure). A real pending resume
        // already queued for this workspace is left intact.
        if (!resume.value.empty()) {
            pending_resume_[workspace] = resume;
        }
        if (ensure_in_flight_.count(workspace) != 0) {
            return;
        }
        ensure_in_flight_.insert(workspace);
        {
            std::lock_guard lock(ensure_mutex_);
            std::erase_if(ensure_requests_, [&](const EnsureRequest& request) {
                return request.workspace == workspace;
            });
            ensure_requests_.push_back(EnsureRequest{workspace, resume});
        }
        ensure_cv_.notify_all();
    }

    void ensure_worker_loop(std::stop_token stop) {
        while (!stop.stop_requested()) {
            EnsureRequest request;
            {
                std::unique_lock lock(ensure_mutex_);
                ensure_cv_.wait(lock, [&] {
                    return stop.stop_requested() || !ensure_requests_.empty();
                });
                if (stop.stop_requested()) {
                    return;
                }
                request = ensure_requests_.front();
                ensure_requests_.pop_front();
            }

            std::optional<SupervisorWorkspace> spec;
            std::string                        notice;
            try {
                if (options_.lifecycle == nullptr) {
                    notice = "cannot start workspace";
                } else if (options_.registry != nullptr &&
                           !options_.registry->findById(request.workspace).has_value()) {
                    notice = "workspace no longer registered";
                } else {
                    // 87-D2/87-A2: the returned connection is discarded (RAII
                    // close), so this is a transient liveness probe: a fresh
                    // non-owning identity, never the durable `options_.identity`.
                    AttachResult attach = options_.lifecycle->ensureRunning(
                        WorkspaceId{request.workspace.value}, probe_attach_identity());
                    (void)attach;   // dropped (RAII close); `attach_workspace` makes
                                    // its own connection. The supervisor presence
                                    // keeps the daemon owned.
                    spec = workspace_spec_from_registry(request.workspace);
                    if (!spec.has_value()) {
                        notice = "cannot start workspace: daemon did not register";
                    }
                }
            } catch (const std::exception& error) {
                notice = "cannot start workspace: " + std::string{error.what()};
            }

            if (stop.stop_requested()) {
                return;   // (H2) never touch `this` after a stop request
            }
            enqueue([this, request, spec, notice = std::move(notice)] {
                ensure_in_flight_.erase(request.workspace);
                if (!spec.has_value()) {
                    pending_resume_.erase(request.workspace);
                    pending_new_session_.erase(request.workspace);
                    // 49-F1: a failed first-prompt spawn never modeled the
                    // workspace, so restore the draft to the empty-screen
                    // composer for a retry.
                    if (model_.workspaces.empty()) {
                        if (const auto pending = pending_creates_.find(request.workspace);
                            pending != pending_creates_.end()) {
                            if (model_.pendingComposer.input.draft.empty()) {
                                model_.pendingComposer.input.draft = std::move(pending->second);
                                model_.pendingComposer.input.cursor =
                                    model_.pendingComposer.input.draft.size();
                                model_.pendingComposer.input.clear_paste_chips();
                            }
                            pending_creates_.erase(pending);
                        }
                    }
                    surface_notice(request.workspace, request.resume, notice);
                    return;
                }
                // `ensureRunning` still succeeds when it attaches to an older
                // daemon and defers the replacement (active turns); surface that
                // note instead of discarding it so a stale build/config is
                // visible before it turns into unexplained denials.
                if (!notice.empty()) {
                    push_notice(notice);
                }
                attach_workspace(*spec);
            });
        }
    }

    // 22 §5.2 (S3, SW13): the single S3/S4 entry point. An attached workspace
    // resumes immediately; a non-live one is spawned and resumed on `Attached`.
    void resume_from_history(const WorkspaceId& workspace, const SessionId& session) {
        const auto connection = connections_.find(workspace);
        if (connection != connections_.end() &&
            connection->second->state() == SupervisorLinkState::Attached) {
            resume_after_attach(workspace, session);
            return;
        }
        ensure_workspace_running(workspace, session);
    }

    void resume_after_attach(const WorkspaceId& workspace, const SessionId& session) {
        // 46-D7.2 (G2-H1; refcounted Rev 5 / O-M6): the SINGLE increment site.
        // Every resume path funnels through here — the `pending_resume_` consume
        // site in `on_link_state`, the explicit already-attached
        // `resume_from_history` branch, and the `--resume` startup path (via
        // `pending_resume_`) — so no call site can omit the marker.
        ++resume_in_flight_[workspace];
        // 77-D3: optimistically model + focus the target at submit, decoupled
        // from the resume reply. No-op for an unmodeled workspace (SW25).
        const bool session_was_modeled = model_.session(session) != nullptr;
        if (model_.beginOpening(workspace, session, opening_title(workspace, session))) {
            opening_pending_.store(true);
        }
        submit_to(workspace, std::string(protocol::method::kSessionResume),
                  nlohmann::json{{"session", session.value}},
                  [this, workspace, session, session_was_modeled](SupervisorReply reply) {
                      if (!reply.ok) {
                          // 22 §5.3 (SW-F3): a stale/unknown stored row yields a
                          // definitive `UnknownSession`; report it distinctly from
                          // a transport failure.
                          const bool unknown =
                              reply.error_code ==
                              static_cast<int>(protocol::AppCode::UnknownSession);
                          // 46-D7.2 (Rev 6 / NEW-1): the failure terminal releases
                          // the marker on entry to the UI action, before the
                          // `unknown`/`surface_notice` split, so BOTH sub-exits are
                          // covered. `recover_unknown_session` must not touch the
                          // marker (it has non-resume callers).
                          enqueue([this, workspace, session, error = reply.error, unknown,
                                   session_was_modeled] {
                              release_resume(workspace);
                              // 77-D3: a failed resume clears the optimistic
                              // placeholder (recovery re-focuses a valid session).
                              model_.endOpening(session);
                              if (unknown) {
                                  recover_unknown_session(workspace, session);
                                  return;
                              }
                              // Undo the optimistic modeling/focus for a session
                              // this resume introduced, so a failed open leaves the
                              // prior focus usable and the SW-F3 notice on the
                              // workspace-independent ring. An already-modeled
                              // session keeps its transcript (OL7) and its
                              // ErrorOccurred notice.
                              if (!session_was_modeled) {
                                  model_.eraseSession(workspace, session);
                                  if (const auto ws = model_.workspaces.find(workspace);
                                      ws != model_.workspaces.end() &&
                                      !ws->second.sessions.empty()) {
                                      model_.focusSessionIn(workspace,
                                                            ws->second.sessions.front().id);
                                  }
                              }
                              surface_notice(workspace, session, "resume failed: " + error);
                          });
                          return;
                      }
                      // 77-D4: record the daemon's authoritative turn status on
                      // the UI thread; the reply callback itself runs on the pump.
                      const std::string status =
                          reply.result.value("status", std::string{});
                      enqueue([this, workspace, session, status] {
                          set_daemon_turn_status(session, status);
                          apply_resume_success(workspace, session);
                          refresh_status_context(workspace, session);
                      });
                  });
    }

    // 46-D7.2 (Rev 6 / NEW-1): the single release seam. Decrements the entry iff
    // it exists and is > 0, erases it at 0, and is a no-op otherwise — so the
    // decrement can never underflow, even if a future caller misuses it. The
    // marker gates the `session.list` reply branch (`count(workspace) == 0`).
    void release_resume(const WorkspaceId& workspace) {
        const auto it = resume_in_flight_.find(workspace);
        if (it == resume_in_flight_.end() || it->second == 0) {
            return;
        }
        if (--it->second == 0) {
            resume_in_flight_.erase(it);
        }
    }

    // The stored header's model (the value `/resume` shows), falling back to
    // the effective config model when the catalog has not delivered the row yet.
    std::string stored_session_model(const WorkspaceId& workspace,
                                     const SessionId& session) const {
        for (const WorkspaceHistory& history : model_.catalog.workspaces) {
            if (history.id != workspace) {
                continue;
            }
            for (const SessionHistoryEntry& entry : history.sessions) {
                if (entry.id == session && !entry.model.empty()) {
                    return entry.model;
                }
            }
            break;
        }
        return effective_model(options_.config);
    }

    // 77-D1/77-D2/OL-X3/OL-F1: the extracted `on_envelope` sink body. Runs on the
    // UI thread.
    void handle_sink_envelope(const WorkspaceId& workspace,
                              const protocol::SessionEnvelope& envelope, bool replay,
                              std::optional<protocol::EventCursor> cursor) {
        if (cursor.has_value()) {
            if (SessionUiState* state = model_.session(envelope.session); state != nullptr) {
                state->applied_through = cursor->value;
            }
        }
        adapter_.onSessionEnvelope(workspace, envelope);
        // OL-X3: reconcile the derived turn after every applied replay envelope,
        // so a late dangling turn is forced Idle in the same UI action that
        // applied it, regardless of the kOpeningTimeout escape's timing.
        if (replay) {
            reconcile_after_replay(envelope.session);
        }
        // 77-D1: only a live (non-replay) AssistantMessage refreshes the gauge.
        if (!replay && envelope.event.type == EventType::AssistantMessage) {
            refresh_status_context(workspace, envelope.session);
        }
        // OL-F1: a live event proves the catch-up ended, so the opening
        // placeholder clears even when the ReplayComplete notice is lost.
        if (!replay) {
            model_.endOpening(envelope.session);
        }
    }

    // 77-D4/X-3: the extracted `on_notice` sink body. Runs on the UI thread.
    void handle_sink_notice(const WorkspaceId& workspace,
                            const protocol::HostNotice& notice) {
        if (notice.kind == protocol::HostNoticeKind::Notification) {
            // Host-wide, so it rings even when the user is viewing another
            // session or workspace. Prefix the monitor session's title when the
            // catalog has it, so the notice says which watch fired.
            std::string text = notice.detail;
            if (notice.session.has_value()) {
                for (const WorkspaceHistory& history : model_.catalog.workspaces) {
                    if (history.id != workspace) {
                        continue;
                    }
                    for (const SessionHistoryEntry& entry : history.sessions) {
                        if (entry.id == *notice.session && !entry.title.empty()) {
                            text = entry.title + ": " + text;
                            break;
                        }
                    }
                    break;
                }
            }
            if (!text.empty()) {
                push_notice(text);
            }
            if (terminal_ != nullptr) {
                (void)terminal_->ringBell();
            }
            return;
        }
        if (notice.kind == protocol::HostNoticeKind::ReplayComplete &&
            notice.session.has_value()) {
            model_.endOpening(*notice.session);
            reconcile_after_replay(*notice.session);
            return;
        }
        if (notice.kind == protocol::HostNoticeKind::SessionClosed &&
            notice.session.has_value()) {
            const auto connection = connections_.find(workspace);
            if (connection != connections_.end()) {
                connection->second->untrack(*notice.session);
            }
            // 95-D16: the session is gone, so its dialog must not linger.
            model_.closePermissionDialogForSession(*notice.session);
        }
        adapter_.onHostNotice(workspace, notice);
        if (notice.kind == protocol::HostNoticeKind::SessionClosed &&
            notice.session.has_value()) {
            reconcile_subagent_path_for(*notice.session, "closed");
        }
        if (notice.kind == protocol::HostNoticeKind::SessionCreated) {
            // 16 §7.6: one refresh fills the new cell's title; the broadcast
            // notice itself carries only the SessionId.
            refresh_sessions(workspace);
        }
    }

    // 77-D4b: record the daemon's turn status for a session. The single writer is
    // the session.resume reply callback (via the harness seam in tests).
    void set_daemon_turn_status(const SessionId& session, std::string status) {
        daemon_turn_status_[session] = std::move(status);
    }

    // 77-D4b: reconcile a replayed session whose recorded daemon turn status is
    // not "Running". An absent entry (an auto-tracked `live` session) is a no-op:
    // never hide a possibly-live turn. Idempotent.
    void reconcile_after_replay(const SessionId& session) {
        const auto it = daemon_turn_status_.find(session);
        if (it == daemon_turn_status_.end()) {
            return;
        }
        if (it->second == "Running") {
            return;
        }
        adapter_.force_idle(session);
    }

    // 77-D3: the label for the opening placeholder. Prefers the modeled
    // SessionCell title, then the `/resume` catalog entry title, then the raw
    // SessionId. Always non-empty.
    std::string opening_title(const WorkspaceId& workspace,
                              const SessionId& session) const {
        if (const auto workspace_it = model_.workspaces.find(workspace);
            workspace_it != model_.workspaces.end()) {
            for (const SessionCell& cell : workspace_it->second.sessions) {
                if (cell.id == session && !cell.title.empty()) {
                    return cell.title;
                }
            }
        }
        for (const WorkspaceHistory& history : model_.catalog.workspaces) {
            if (history.id != workspace) {
                continue;
            }
            for (const SessionHistoryEntry& entry : history.sessions) {
                if (entry.id == session && !entry.title.empty()) {
                    return entry.title;
                }
            }
            break;
        }
        return session.value;
    }

    // 77-D3/N1/N2: the timer loop's opening-expiry scheduling decision, factored
    // out of the timer lambda so the decision itself is hermetic-testable. While a
    // session is opening it delivers the expiry closure to `post` at most once per
    // kPresencePostInterval, independent of `animation_active_`. Returns true iff
    // it posted, so the timer body skips the presence heartbeat this tick.
    bool maybe_post_opening_expiry(
        std::chrono::steady_clock::time_point now,
        const std::function<void(std::function<void()>)>& post) {
        if (!opening_pending_.load()) {
            return false;
        }
        if (now - last_opening_post < kPresencePostInterval) {
            return false;
        }
        last_opening_post = now;
        post([this] { expire_openings(); });
        return true;
    }

    // 77-D3/N1: the timer's expiry callback, run on the UI thread from the Task
    // `maybe_post_opening_expiry` posts. Ages out any opening past
    // kOpeningTimeout, reconciles each expired session's derived state (OL-X2),
    // and recomputes opening_pending_.
    void expire_openings() {
        for (const SessionId& session :
             model_.expireOpenings(std::chrono::steady_clock::now())) {
            reconcile_after_replay(session);
        }
        opening_pending_.store(model_.hasAnyOpening());
    }

    // 22 §5.2 (SW25, MEDIUM-1): the success branch must never inject a workspace.
    // A workspace evicted between the submit and its reply is reported through
    // `surface_notice` and left unmodeled.
    void apply_resume_success(const WorkspaceId& workspace, const SessionId& session) {
        // 46-D7.2 (Rev 6 / NEW-1): the success terminal releases the marker on
        // entry, before the "workspace no longer open" early return, so a single
        // decrement covers both exits.
        release_resume(workspace);
        // 97-D7: an explicit resume has decided this workspace's attachment; a
        // later refresh must create if this session is deleted, never join.
        attach_decided_.insert(workspace);
        if (model_.workspaces.count(workspace) == 0) {
            surface_notice(workspace, session,
                           "session resumed in a workspace that is no longer open");
            return;
        }
        SessionUiState& state = model_.ensureSessionIn(workspace, session);
        // Hydrate the display model here: a stored session resumed into a fresh
        // process is unmodeled, and `refresh_sessions` is not guaranteed to run
        // for it (it only hydrates sessions the daemon reports as `live`).
        if (state.status.model.empty()) {
            // 53-D3.1: the catalog stores the wire id; the status line shows the
            // canonical entry-name-else-id value.
            state.status.model =
                display_model(options_.config, stored_session_model(workspace, session));
        }
        model_.ensureCellIn(workspace, session);
        // Subscribe here, not only via the `SessionCreated` notice: that notice
        // refreshes `session.list`, which tracks only daemon-reported `live`
        // sessions. A daemon predating that flag leaves the resume unsubscribed.
        if (const auto connection = connections_.find(workspace);
            connection != connections_.end()) {
            // 77-D2: seed the subscribe from the model's retained applied-through
            // cursor so an already-materialized transcript is not re-replayed;
            // a fresh open (empty cursor) still subscribes from Beginning.
            const std::string& through = state.applied_through;
            connection->second->track(
                session, through.empty()
                             ? std::nullopt
                             : std::optional<protocol::EventCursor>{
                                   protocol::EventCursor{through}});
        }
        // 22 §5.2 "focus only; no session.activate": `focusSession` sets the
        // workspace's active session and switches `activeWorkspaceId`, so a
        // session selected in another workspace becomes the visible one.
        model_.focusSession(session);
        sync_subagent_subscriptions();
    }

    // 78-D1/D9: the `/fork` caller. Branches the focused session in the same
    // workspace daemon; the parent keeps running (78-D6).
    void fork_session(const std::string& args) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            push_notice("no active session to fork");
            return;
        }
        const SessionUiState* focused = model_.activeSession();
        if (focused != nullptr && focused->subagent) {
            push_notice("subagent sessions are not forkable (/subagents)");
            return;
        }
        std::optional<std::int64_t> seed;
        if (!args.empty()) {
            std::int64_t n = 0;
            const auto [ptr, ec] =
                std::from_chars(args.data(), args.data() + args.size(), n);
            if (ec != std::errc{} || ptr != args.data() + args.size() || n < 0) {
                push_notice("usage: /fork [<resolved-view-index>]");
                return;
            }
            seed = n;
        }
        const WorkspaceId id = workspace->id;
        const SessionId   parent = workspace->activeSessionId();
        nlohmann::json params{{"session", parent.value}};
        if (seed.has_value()) {
            params["seed_length"] = *seed;
        }
        submit_to(id, std::string(protocol::method::kSessionFork), std::move(params),
                  [this, id, parent](SupervisorReply reply) {
                      enqueue([this, id, parent, reply = std::move(reply)]() mutable {
                          if (!reply.ok) {
                              surface_notice(id, parent, "fork failed: " + reply.error);
                              return;
                          }
                          const std::string child =
                              reply.result.value("session", std::string{});
                          if (child.empty()) {
                              surface_notice(id, parent, "fork failed: empty reply");
                              return;
                          }
                          apply_fork_success(id, SessionId{child});
                      });
                  });
    }

    // 78-D5: the child is already live in the daemon (lease + agent + junction),
    // so no resume is issued. Mirrors `apply_resume_success`'s focus-only shape.
    void apply_fork_success(const WorkspaceId& workspace, const SessionId& child) {
        if (model_.workspaces.count(workspace) == 0) {
            surface_notice(workspace, child,
                           "forked session in a workspace that is no longer open");
            return;
        }
        SessionUiState& state = model_.ensureSessionIn(workspace, child);
        if (state.status.model.empty()) {
            state.status.model =
                display_model(options_.config, stored_session_model(workspace, child));
        }
        model_.ensureCellIn(workspace, child);
        if (const auto connection = connections_.find(workspace);
            connection != connections_.end()) {
            connection->second->track(child);
        }
        model_.focusSession(child);
        sync_subagent_subscriptions();
        push_notice("forked -> " + child.value);
    }

    // 79-D1/D5: `/rewind` opens the turn picker. Read-only until Enter: the only
    // wire call here is `session.rewind_targets`.
    void open_rewind(const std::string&) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            push_notice("no active session to rewind");
            return;
        }
        const SessionUiState* focused = model_.activeSession();
        if (focused != nullptr && focused->subagent) {
            push_notice("subagent sessions are not rewindable (/subagents)");
            return;
        }
        const WorkspaceId id      = workspace->id;
        const SessionId   session = workspace->activeSessionId();
        rewind_query_             = session;
        submit_to(id, std::string(protocol::method::kSessionRewindTargets),
                  nlohmann::json{{"session", session.value}},
                  [this, id, session](SupervisorReply reply) {
                      enqueue([this, id, session, reply = std::move(reply)]() mutable {
                          if (!reply.ok) {
                              rewind_query_.reset();
                              surface_notice(id, session, "rewind failed: " + reply.error);
                              return;
                          }
                          open_rewind_overlay(id, session,
                                              reply.result.get<protocol::RewindTargets>());
                      });
                  });
    }

    // 79-D5/D6: turn the RPC projection into picker rows and open the overlay.
    void open_rewind_overlay(const WorkspaceId& workspace, const SessionId& session,
                             protocol::RewindTargets targets) {
        rewind_query_.reset();
        if (model_.activeWorkspace() == nullptr ||
            model_.activeWorkspace()->activeSessionId() != session) {
            return;
        }
        std::vector<RewindTargetView> views;
        views.reserve(targets.targets.size());
        for (const protocol::RewindTarget& target : targets.targets) {
            views.push_back(RewindTargetView{
                TurnId{target.turn}, target.boundary_index, target.started_at_ms,
                target.prompt, make_rewind_summary(target.started_at_ms, target.prompt),
                target.file_change_count});
        }
        model_.rewind.prev_mode = model_.mode;
        model_.rewind.open_with(workspace, session, targets.view_length, std::move(views));
        model_.mode = UiMode::Rewind;
        model_.dirty.markAggregate();
    }

    // 79-D6/57-D4: the picker consumes every key while it owns the screen.
    bool handle_rewind(const ftxui::Event& event) {
        if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlC) {
            model_.rewind.close();
            model_.mode = model_.rewind.prev_mode;
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::ArrowDown ||
            (event.is_character() && event.character() == "j")) {
            model_.rewind.moveDown();
            return true;
        }
        if (event == ftxui::Event::ArrowUp ||
            (event.is_character() && event.character() == "k")) {
            model_.rewind.moveUp();
            return true;
        }
        if (event == ftxui::Event::Return) {
            if (const RewindTargetView* target = model_.rewind.selected();
                target != nullptr) {
                open_rewind_action(*target);
            } else {
                model_.rewind.close();
                model_.mode = model_.rewind.prev_mode;
                model_.dirty.markAggregate();
            }
            return true;
        }
        return true;
    }

    // 79-D3/D10: branch the frozen parent at the chosen boundary via spec 78's
    // `session.fork`, then restore the prompt on the child.
    void rewind_to(const RewindTargetView& target) {
        const SessionId   parent = model_.rewind.session;
        const WorkspaceId id     = model_.rewind.workspace;
        if (target.boundary_index >= model_.rewind.view_length) {
            push_notice("already at the current state");
            model_.rewind.close();
            model_.mode = model_.rewind.prev_mode;
            return;
        }
        const std::string prompt = target.prompt;
        const std::int64_t seed  = target.boundary_index;
        model_.rewind.close();
        model_.mode = model_.rewind.prev_mode;
        nlohmann::json params{{"session", parent.value}, {"seed_length", seed}};
        submit_to(id, std::string(protocol::method::kSessionFork), std::move(params),
                  [this, id, parent, prompt](SupervisorReply reply) {
                      enqueue([this, id, parent, prompt, reply = std::move(reply)]() mutable {
                          if (!reply.ok) {
                              surface_notice(id, parent, "rewind failed: " + reply.error);
                              return;
                          }
                          const std::string child =
                              reply.result.value("session", std::string{});
                          if (child.empty()) {
                              surface_notice(id, parent, "rewind failed: empty reply");
                              return;
                          }
                          apply_rewind_success(id, SessionId{child}, prompt);
                      });
                  });
    }

    // 79-D4: mirrors 78's apply_fork_success (model/track/focus, no
    // session.activate), then writes the chosen prompt into the child composer.
    void apply_rewind_success(const WorkspaceId& workspace, const SessionId& child,
                              const std::string& prompt) {
        if (model_.workspaces.count(workspace) == 0) {
            surface_notice(workspace, child,
                           "rewound session in a workspace that is no longer open");
            return;
        }
        SessionUiState& state = model_.ensureSessionIn(workspace, child);
        if (state.status.model.empty()) {
            state.status.model =
                display_model(options_.config, stored_session_model(workspace, child));
        }
        model_.ensureCellIn(workspace, child);
        if (const auto connection = connections_.find(workspace);
            connection != connections_.end()) {
            connection->second->track(child);
        }
        model_.focusSession(child);
        sync_subagent_subscriptions();
        if (!prompt.empty()) {
            state.input.draft  = prompt;
            state.input.cursor = prompt.size();
            state.input.clear_paste_chips();
        } else {
            push_notice("rewound -> " + child.value + " (prompt unavailable)");
            model_.dirty.markAggregate();
            return;
        }
        push_notice("rewound -> " + child.value + " (prompt restored)");
        model_.dirty.markAggregate();
    }

    // 80-D9: Enter on the list opens the action menu; the list stays open so
    // Escape/cancel returns to it.
    void open_rewind_action(const RewindTargetView& target) {
        model_.rewind_action.prev_mode = model_.mode;
        model_.rewind_action.open_with(model_.rewind.workspace, model_.rewind.session,
                                       target.turn, target.file_change_count);
        model_.mode = UiMode::RewindAction;
        model_.dirty.markAggregate();
    }

    // 80-D9/sec.8: the action menu consumes every key while it owns the screen.
    bool handle_rewind_action(const ftxui::Event& event) {
        if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlC) {
            apply_rewind_action(RewindAction::Cancel);
            return true;
        }
        if (event == ftxui::Event::ArrowDown ||
            (event.is_character() && event.character() == "j")) {
            model_.rewind_action.moveDown();
            return true;
        }
        if (event == ftxui::Event::ArrowUp ||
            (event.is_character() && event.character() == "k")) {
            model_.rewind_action.moveUp();
            return true;
        }
        if (event == ftxui::Event::Return) {
            if (const RewindAction* action = model_.rewind_action.selected()) {
                apply_rewind_action(*action);
            } else {
                apply_rewind_action(RewindAction::Cancel);
            }
            return true;
        }
        if (event.is_character() && event.character().size() == 1) {
            const char key = event.character().front();
            if (key >= '1' && key <= '4') {
                const auto candidate = static_cast<RewindAction>(key - '1');
                for (const RewindAction action : model_.rewind_action.actions) {
                    if (action == candidate) {
                        apply_rewind_action(candidate);
                        break;
                    }
                }
            }
        }
        return true;
    }

    // 80-D10: dispatch the chosen action. Conversation restore reuses spec 79's
    // `rewind_to`; code restore calls the new `session.restore_code`.
    void apply_rewind_action(RewindAction action) {
        if (action == RewindAction::Cancel) {
            const UiMode restore = model_.rewind_action.prev_mode;
            model_.rewind_action.close();
            model_.mode = restore;
            model_.dirty.markAggregate();
            return;
        }
        const WorkspaceId id      = model_.rewind_action.workspace;
        const SessionId   session = model_.rewind_action.session;
        const TurnId      turn    = model_.rewind_action.turn;

        const RewindTargetView* target = nullptr;
        for (const RewindTargetView& row : model_.rewind.targets) {
            if (row.turn == turn) {
                target = &row;
                break;
            }
        }
        model_.rewind_action.close();
        if (target == nullptr) {
            model_.rewind.close();
            model_.mode = UiMode::Conversation;
            model_.dirty.markAggregate();
            return;
        }

        if (action == RewindAction::RestoreCode ||
            action == RewindAction::RestoreCodeAndConversation) {
            restore_code(id, session, turn);
        }
        if (action == RewindAction::RestoreConversation ||
            action == RewindAction::RestoreCodeAndConversation) {
            rewind_to(*target);
        } else {
            model_.rewind.close();
            model_.mode = model_.rewind.prev_mode;
            model_.dirty.markAggregate();
        }
    }

    // 80-D8: issue `session.restore_code`; the reply is gated by `restore_query_`
    // so a focus change drops it (mirrors 79-F11).
    void restore_code(const WorkspaceId& workspace, const SessionId& session, TurnId turn) {
        restore_query_ = std::make_pair(session, turn);
        submit_to(workspace, std::string(protocol::method::kSessionRestoreCode),
                  nlohmann::json{{"session", session.value}, {"turn", turn}},
                  [this, workspace, session](SupervisorReply reply) {
                      enqueue([this, workspace, session, reply = std::move(reply)]() mutable {
                          if (!restore_query_.has_value() ||
                              restore_query_->first != session) {
                              restore_query_.reset();
                              return;
                          }
                          restore_query_.reset();
                          if (!reply.ok) {
                              surface_notice(workspace, session,
                                             "restore failed: " + reply.error);
                              return;
                          }
                          apply_restore_report(workspace, session,
                                               reply.result.get<protocol::RestoreReport>());
                      });
                  });
    }

    // 80-D6: surface the per-file report as a status-bar notice.
    void apply_restore_report(const WorkspaceId& workspace, const SessionId& session,
                              protocol::RestoreReport report) {
        std::string message;
        if (report.expired) {
            message = report.detail.empty()
                          ? "checkpoint expired; code restore unavailable"
                          : report.detail;
        } else {
            message = "restored " + std::to_string(report.restored) + " file(s)";
            if (report.skipped > 0) {
                message += ", skipped " + std::to_string(report.skipped);
            }
            if (report.failed > 0) {
                message += ", failed " + std::to_string(report.failed);
            }
            if (!report.detail.empty()) {
                message += " - " + report.detail;
            }
        }
        surface_notice(workspace, session, message);
    }

    // 45-D10.8 (45-F23): drop a daemon-rejected session (which clears the focus
    // through the single mutator), report it, then focus the workspace's first
    // remaining session or create one when none remain, so the focus never
    // dangles on a session the daemon will reject.
    void recover_unknown_session(const WorkspaceId& workspace, const SessionId& session) {
        model_.eraseSession(workspace, session);
        daemon_turn_status_.erase(session);
        // 58-E42: a dropped child's subscription is released and the path popped.
        reconcile_subagent_path();
        push_notice("session no longer exists");
        const auto it = model_.workspaces.find(workspace);
        if (it == model_.workspaces.end()) {
            return;
        }
        if (!it->second.sessions.empty()) {
            model_.focusSessionIn(workspace, it->second.sessions.front().id);
            sync_subagent_subscriptions();
        } else {
            create_session(workspace, std::string{});
        }
    }

    // 49-D1: mirrors `find_or_register_workspace` (src/cli/cli.cpp), which is in
    // that TU's anonymous namespace and unreachable here. Resolves the cwd row
    // through the supervisor's own registry handle, registering it if absent.
    // Never spawns.
    std::optional<WorkspaceId> resolve_or_register_workspace(
        const std::filesystem::path& canonical) {
        if (options_.registry == nullptr || canonical.empty()) {
            return std::nullopt;
        }
        try {
            if (const std::optional<WorkspaceRecord> row =
                    options_.registry->findByCanonicalPath(canonical)) {
                return WorkspaceId{row->id.value};
            }
            const WorkspaceRecord row =
                options_.registry->registerWorkspace(canonical, canonical.filename().string());
            return WorkspaceId{row.id.value};
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }

    std::optional<SupervisorWorkspace> workspace_spec_from_registry(
        const WorkspaceId& workspace) const {
        if (options_.registry == nullptr) {
            return std::nullopt;
        }
        const std::optional<WorkspaceRecord> row = options_.registry->findById(workspace);
        if (!row.has_value() || !row->host.has_value()) {
            return std::nullopt;
        }
        SupervisorWorkspace spec;
        spec.id          = WorkspaceId{row->id.value};
        spec.cwd         = row->canonicalPath.string();
        spec.title       = row->displayTitle;
        spec.socket_path = row->host->socketPath.string();
        spec.boot_id     = row->host->bootId.value;
        return spec;
    }

    // A watched workspace is expected to stay alive even when the user is in
    // another project. If its daemon died, the Dead link must spawn a
    // replacement rather than retry the stale socket forever.
    [[nodiscard]] bool workspace_has_persisted_watch(const WorkspaceId& workspace) const {
        if (options_.registry == nullptr) {
            return false;
        }
        try {
            const std::optional<WorkspaceRecord> row = options_.registry->findById(workspace);
            if (!row.has_value()) {
                return false;
            }
            std::filesystem::path watch_state =
                workspace_watch_state_path(row->canonicalPath);
            std::error_code watch_error;
            if (!std::filesystem::exists(watch_state, watch_error)) {
                // Pre-host-key workspaces kept one shared file.
                const std::filesystem::path legacy =
                    row->canonicalPath / ".ymh" / "watches.json";
                if (std::filesystem::is_regular_file(legacy, watch_error)) {
                    watch_state = legacy;
                }
            }
            std::ifstream input{watch_state, std::ios::binary};
            if (!input) {
                return false;
            }
            const std::string body{std::istreambuf_iterator<char>(input),
                                   std::istreambuf_iterator<char>()};
            const std::optional<std::vector<WatchSpec>> parsed = parse_watch_state(body);
            return parsed.has_value() && !parsed->empty();
        } catch (const std::exception&) {
            return false;
        }
    }

    void on_scan(std::vector<SupervisorWorkspace> live) {
        enqueue([this, live = std::move(live)] {
            std::set<WorkspaceId> live_ids;
            for (const SupervisorWorkspace& spec : live) {
                live_ids.insert(spec.id);
            }
            for (const SupervisorWorkspace& spec : live) {
                const auto connection = connections_.find(spec.id);
                const auto pinned = specs_.find(spec.id);
                if (connection == connections_.end() || pinned == specs_.end()) {
                    continue;
                }
                if (pinned->second.boot_id != spec.boot_id) {
                    connection->second->stop();
                    connections_.erase(connection);
                    specs_.erase(pinned);
                    model_.eraseWorkspace(spec.id);
                    // 58-E45: a boot-id-change eviction drops any viewed child.
                    reconcile_subagent_path();
                }
            }
            for (const SupervisorWorkspace& spec : live) {
                attach_workspace(spec);
            }
            for (const WorkspaceId& id : live_ids) {
                const auto it = model_.workspaces.find(id);
                const auto connection = connections_.find(id);
                if (it != model_.workspaces.end() && connection != connections_.end() &&
                    connection->second->state() == SupervisorLinkState::Attached) {
                    it->second.live = true;
                }
            }
            if (model_.mode != UiMode::ExitConfirm) {
                evict_dead_workspaces(live_ids);
            }
            resnapshot_switcher();
        });
    }

    void evict_dead_workspaces(const std::set<WorkspaceId>& live_ids) {
        std::set<WorkspaceId> connecting_ids;
        for (const auto& [id, connection] : connections_) {
            if (connection->state() == SupervisorLinkState::Connecting) {
                connecting_ids.insert(id);
            }
        }
        std::vector<WorkspaceId> doomed =
            switcher_eviction_candidates(model_.workspaces, live_ids, connecting_ids);
        // 22 §3.2 rule 8 (M5, SW21): a scan tick landing during an in-flight
        // spawn must not erase the workspace or its `pending_resume_`; the later
        // `Attached` still consumes it.
        std::erase_if(doomed, [this](const WorkspaceId& id) {
            return ensure_in_flight_.count(id) != 0;
        });
        std::optional<UiModel::StoppedWorkspace> stopped;
        for (const WorkspaceId& id : doomed) {
            const bool active_stopped = id == model_.activeWorkspaceId;
            if (active_stopped) {
                stopped = UiModel::StoppedWorkspace{
                    id, workspace_label(id),
                    model_.activeWorkspace() != nullptr
                        ? model_.activeWorkspace()->activeSessionId()
                        : SessionId{}};
            }
            if (auto connection = connections_.find(id); connection != connections_.end()) {
                connection->second->stop();
                connections_.erase(connection);
            }
            specs_.erase(id);
            pending_creates_.erase(id);
            pending_new_session_.erase(id);
            pending_resume_.erase(id);
            model_.eraseWorkspace(id, /*promote_active=*/!active_stopped);
            // 58-E37: after `eraseWorkspace` (so the reconcile can pop); the
            // connection is already gone, so the subscription calls are no-ops
            // while the model/adapter cleanup still runs.
            reconcile_subagent_path();
        }
        if (stopped.has_value()) {
            const std::string label = stopped->label;
            model_.stoppedWorkspace = std::move(*stopped);
            push_notice("workspace " + label + " stopped — press Enter to restart it");
        }
        if (!doomed.empty()) {
            model_.dirty.markAggregate();
        }
    }

    void tick_presence() {
        if (!presence_.has_value()) {
            return;
        }
        const auto now = options_.monotonic_clock();
        if (last_presence_tick_ == std::chrono::steady_clock::time_point{}) {
            last_presence_tick_ = now;
            return;
        }
        if (now - last_presence_tick_ < presence_->heartbeat_interval()) {
            return;
        }
        last_presence_tick_ = now;

        bool updated = false;
        try {
            updated = presence_->heartbeat(epoch_ms(options_.wall_clock()));
        } catch (const std::exception&) {
            updated = false;
        }
        if (updated) {
            return;
        }
        try {
            presence_->reRegister();
        } catch (const std::exception&) {
        }
        for (auto& [id, connection] : connections_) {
            (void)id;
            connection->forceReconnect();
        }
    }

    void on_link_state(const WorkspaceId& workspace, SupervisorLinkState state,
                       std::string detail) {
        enqueue([this, workspace, state, detail = std::move(detail)] {
            const auto it = model_.workspaces.find(workspace);
            if (it == model_.workspaces.end()) {
                return;
            }
            // A DaemonShuttingDown notice (host.shutdown/daemon stop) is a
            // deliberate stop, not a crash. Suppress watched auto-respawn.
            const bool deliberate_stop =
                state == SupervisorLinkState::Dead &&
                it->second.daemonStatus == DaemonStatus::Stopping;
            if (deliberate_stop) {
                explicitly_stopped_.insert(workspace);
            }
            it->second.daemonStatus = daemon_status_for(state);
            apply_daemon_status_liveness(it->second, it->second.daemonStatus);
            // A failed attach must be visible even when the workspace has no
            // modeled session yet: the pane is otherwise empty/black with no
            // diagnostic. `Dead` repeats on every reconnect attempt, so notify
            // only when the reason changes or after a cooldown.
            if (state == SupervisorLinkState::Dead && !detail.empty()) {
                const auto now = std::chrono::steady_clock::now();
                auto&      last = last_link_notice_[workspace];
                if (last.first != detail ||
                    last.second.time_since_epoch().count() == 0 ||
                    now - last.second >= std::chrono::seconds(10)) {
                    last = {detail, now};
                    const std::string& title =
                        it->second.title.empty() ? it->second.cwd : it->second.title;
                    push_notice("workspace " + title + ": " + detail);
                }
            }
            if (state == SupervisorLinkState::Dead) {
                const auto now = std::chrono::steady_clock::now();
                auto&      last = last_dead_ensure_[workspace];
                if (last.time_since_epoch().count() == 0 ||
                    now - last >= std::chrono::seconds(5)) {
                    last = now;
                    if (!explicitly_stopped_.contains(workspace) &&
                        workspace_has_persisted_watch(workspace)) {
                        ensure_workspace_running(workspace, SessionId{});
                    }
                }
            }
            // 77-D3: a dropped link can never deliver ReplayComplete, so clear
            // every optimistic placeholder in the workspace.
            if (state == SupervisorLinkState::Detached ||
                state == SupervisorLinkState::Dead) {
                model_.endOpeningsIn(workspace);
                // 95-D16: a dropped link can never deliver the notice, so the
                // workspace's open dialog must not block the composer.
                model_.closePermissionDialogForWorkspace(workspace);
            }
            model_.dirty.markAggregate();
            // 58-E36: fast-path guard; inert while the child state survives (the
            // real clear is the eviction, E37).
            if (state == SupervisorLinkState::Dead &&
                model_.activeWorkspaceId == workspace && !model_.subagent_path.empty()) {
                reconcile_subagent_path();
            }
            if (state == SupervisorLinkState::Attached) {
                // 49-D1 step 6: a lazily-created workspace's first prompt rides
                // `pending_creates_`. Consume it BEFORE `refresh_sessions`, whose
                // auto-create branch would otherwise claim the empty
                // `activeSessionId` first and drop the draft.
                if (const auto pending_create = pending_creates_.find(workspace);
                    pending_create != pending_creates_.end() && !pending_create->second.empty()) {
                    std::string draft = std::move(pending_create->second);
                    pending_creates_.erase(pending_create);
                    if (model_.activeWorkspaceId.value.empty()) {
                        model_.activeWorkspaceId = workspace;
                    }
                    create_session(workspace, std::move(draft));
                }
                // `/new <dir>`: the target workspace was not live when the
                // command ran, so its create waited for this transition. Submit
                // it before `refresh_sessions`, whose auto-create branch would
                // otherwise race the pending create.
                if (pending_new_session_.erase(workspace) != 0) {
                    create_session(workspace, std::string{});
                }
                refresh_sessions(workspace);
                // 25 review M3: a plain re-attach does not re-activate, so
                // refresh the status context for the already-active session.
                if (!it->second.activeSessionId().value.empty()) {
                    refresh_status_context(workspace, it->second.activeSessionId());
                }
                // 22 §5.1 (S3/S4, SW14/SW15): consume the pending resume exactly
                // once per successful attach through the shared resume path.
                const auto pending = pending_resume_.find(workspace);
                if (pending != pending_resume_.end()) {
                    const SessionId session = pending->second;
                    pending_resume_.erase(pending);
                    resume_after_attach(workspace, session);
                }
            }
            resnapshot_switcher();
        });
    }

    void activate_session(const WorkspaceId& workspace, const SessionId& session) {
        model_.focusSessionIn(workspace, session);
        sync_subagent_subscriptions();
    }

    // The Live switcher's session source is the daemon's OPEN/LIVE set, never
    // stored-but-closed history. `session.list` still enumerates every stored
    // session (its pinned contract) and tags each with a `live` flag; only live
    // entries become cells and are subscribed. The focus/create decision is
    // scoped to the user's ACTIVE workspace: a background workspace is only
    // observed (its live sessions render as leaves) and never steals focus.
    // 97-D7: a launch with live sessions joins the LAST-USED one (max
    // `updated_at_ms`, tie: highest ordinal); `--new` or no live session creates
    // a fresh one. The reply is gated while a resume is in flight so a list reply
    // that lands between a resume submit and its reply cannot create a stray
    // session. `attach_decided_` makes the decision once per launch.
    void refresh_sessions(const WorkspaceId& workspace) {
        const auto connection = connections_.find(workspace);
        if (connection == connections_.end()) {
            return;
        }
        submit_session_list(
            workspace, [this, workspace](SupervisorReply reply) {
                struct LiveSessionRow {
                    SessionId    id;
                    std::string  title;
                    std::int64_t updated_at_ms = 0;
                    std::int64_t ordinal       = 0;
                };
                std::vector<LiveSessionRow> live;
                if (reply.ok && reply.result.is_array()) {
                    for (const nlohmann::json& entry : reply.result) {
                        const std::string id = entry.value("id", std::string{});
                        if (id.empty()) {
                            continue;
                        }
                        // Watch monitors and other daemon-owned background
                        // sessions are not user conversations: never auto-join
                        // one on launch and never render it as a live cell.
                        if (entry.value("internal", false)) {
                            continue;
                        }
                        // 58-E18: a resident child is neither auto-tracked nor
                        // given a cell; only entered children are tracked.
                        if (entry.value("kind", std::string{}) == "subagent") {
                            continue;
                        }
                        if (entry.value("live", false)) {
                            live.push_back(LiveSessionRow{
                                SessionId{id}, entry.value("title", std::string{}),
                                entry.value("updated_at_ms", std::int64_t{0}),
                                entry.value("ordinal", std::int64_t{0})});
                        }
                    }
                }
                const auto connection_it = connections_.find(workspace);
                if (connection_it != connections_.end()) {
                    for (const auto& entry : live) {
                        connection_it->second->track(entry.id);
                    }
                }
                enqueue([this, workspace, live = std::move(live)] {
                    const auto it = model_.workspaces.find(workspace);
                    if (it == model_.workspaces.end()) {
                        return;
                    }
                    for (const auto& entry : live) {
                        SessionUiState& state = model_.ensureSessionIn(workspace, entry.id);
                        if (state.status.model.empty()) {
                            state.status.model = display_model(
                                options_.config, effective_model(options_.config));
                        }
                        model_.ensureCellIn(workspace, entry.id);
                        model_.setCellTitle(workspace, entry.id, entry.title);
                    }
                    // 97-D7: a reconnect/reattach that already has a session has
                    // already decided; it must never join a different one later.
                    if (!it->second.activeSessionId().value.empty()) {
                        attach_decided_.insert(workspace);
                    }
                    if (it->second.activeSessionId().value.empty() &&
                        model_.activeWorkspaceId == workspace &&
                        resume_in_flight_.count(workspace) == 0) {
                        if (options_.force_new_session || live.empty()) {
                            // 97-D7: `--new` or a first launch creates.
                            attach_decided_.insert(workspace);
                            create_session(workspace, std::string{});
                        } else if (attach_decided_.insert(workspace).second) {
                            // 97-D7: join the last-used live session. Ordinal is
                            // creation order, so it is only a tie-break; the
                            // last-use key is `updated_at_ms`.
                            const LiveSessionRow* newest = nullptr;
                            for (const auto& entry : live) {
                                if (newest == nullptr ||
                                    entry.updated_at_ms > newest->updated_at_ms ||
                                    (entry.updated_at_ms == newest->updated_at_ms &&
                                     entry.ordinal > newest->ordinal)) {
                                    newest = &entry;
                                }
                            }
                            if (newest != nullptr) {
                                activate_session(workspace, newest->id);
                                refresh_status_context(workspace, newest->id);
                            }
                        } else {
                            // The active session was deleted: create, never join
                            // another pre-existing live session.
                            create_session(workspace, std::string{});
                        }
                    }
                });
            });
    }

    // 46-D7 test seam (N6), mirroring `submit_agent`: when
    // `session_list_replies_installed_`, deliver the canned reply instead of
    // hitting the connection. `refresh_sessions` submits through this.
    void submit_session_list(const WorkspaceId& workspace, SupervisorConnection::ReplyFn reply) {
        if (!session_list_replies_installed_) {
            submit_to(workspace, std::string(protocol::method::kSessionList),
                      nlohmann::json::object(), std::move(reply));
            return;
        }
        SupervisorReply canned;
        canned.ok         = session_list_error_ == 0;
        canned.result     = session_list_reply_;
        canned.error_code = session_list_error_;
        canned.error      = canned.ok ? std::string{} : "stubbed error";
        reply(std::move(canned));
    }

    // Creates a session through the daemon and activates it. De-duplicated per
    // workspace: concurrent callers share one `session.create`, and a prompt
    // supplied while a create is in flight is sent once the daemon confirms it.
    void create_session(const WorkspaceId& workspace, std::string prompt_text) {
        const auto connection = connections_.find(workspace);
        if (connection == connections_.end()) {
            return;
        }
        const auto pending = pending_creates_.find(workspace);
        if (pending != pending_creates_.end()) {
            if (pending->second.empty() && !prompt_text.empty()) {
                pending->second = std::move(prompt_text);
            }
            return;
        }
        pending_creates_.emplace(workspace, std::move(prompt_text));
        nlohmann::json create_params{{"title", "tui"}};
        if (!preferred_model_.empty()) {
            create_params["model"] = preferred_model_;
        }
        if (!preferred_agent_.empty()) {
            create_params["agent_preset"] = preferred_agent_;
        }
        submit_to(workspace, std::string(protocol::method::kSessionCreate),
                  std::move(create_params), [this, workspace](SupervisorReply reply) {
                std::string session;
                if (reply.ok) {
                    session = reply.result.value("session", std::string{});
                }
                if (!session.empty()) {
                    const auto connection_it = connections_.find(workspace);
                    if (connection_it != connections_.end()) {
                        connection_it->second->track(SessionId{session});
                    }
                }
                enqueue([this, workspace, session, error = reply.error] {
                    apply_create_reply(workspace, SessionId{session}, error);
                });
            });
    }

    // RB-15 (22 §5.2/SW25 generalised): the `session.create` reply must never
    // inject a workspace. A workspace evicted between the submit and its reply
    // is reported through `surface_notice` and left unmodeled; a create failure
    // is likewise surfaced there rather than being swallowed.
    void apply_create_reply(const WorkspaceId& workspace, const SessionId& session,
                            std::string error) {
        std::string queued;
        const auto pending_it = pending_creates_.find(workspace);
        if (pending_it != pending_creates_.end()) {
            queued = pending_it->second;
            pending_creates_.erase(pending_it);
        }
        if (model_.workspaces.count(workspace) == 0) {
            surface_notice(
                workspace, session,
                session.value.empty()
                    ? "cannot create session: workspace is no longer open"
                    : "session created in a workspace that is no longer open");
            return;
        }
        if (session.value.empty()) {
            surface_notice(workspace, session,
                           error.empty() ? "cannot create session"
                                         : "cannot create session: " + error);
            return;
        }
        SessionUiState& state = model_.ensureSessionIn(workspace, session);
        if (state.status.model.empty()) {
            state.status.model =
                display_model(options_.config, effective_model(options_.config));
        }
        model_.ensureCellIn(workspace, session);
        activate_session(workspace, session);
        // 25 review M3: a newly created session must refresh the context too.
        refresh_status_context(workspace, session);
        if (!queued.empty()) {
            prompt(workspace, session, queued);
        }
        // 17 §6 (RB-10): re-list so the created session's title ("tui") populates
        // its cell via the pinned setCellTitle path.
        refresh_sessions(workspace);
    }

    // Sends `text` as the session's next prompt. Files staged by `/image` for
    // that session are folded into a full user `Message` (text block first,
    // then the images), which the daemon accepts in place of the plain string;
    // the staging is consumed here so one attach rides exactly one prompt.
    void prompt(const WorkspaceId& workspace, const SessionId& session, const std::string& text) {
        // `@path` mentions are submitted as permission-aware path references:
        // the agent's file tools do the reading, so workspace/path policy stays
        // the only way a referenced file enters context.
        const std::string effective = append_mention_context(text, extract_mentions(text));
        nlohmann::json message = effective;
        if (const auto staged = staged_images_.find(session);
            staged != staged_images_.end() && !staged->second.empty()) {
            Message user_message;
            user_message.role = Role::User;
            if (!effective.empty()) {
                ContentBlock text_block;
                text_block.kind = ContentBlockKind::Text;
                text_block.text = effective;
                user_message.content.push_back(std::move(text_block));
            }
            for (StagedImage& image : staged->second) {
                ContentBlock block;
                block.kind       = ContentBlockKind::Image;
                block.media_type = std::move(image.media_type);
                block.data       = std::move(image.data);
                user_message.content.push_back(std::move(block));
            }
            staged_images_.erase(staged);
            message = nlohmann::json(user_message);
        }
        submit_to(workspace, std::string(protocol::method::kAgentPrompt),
                  nlohmann::json{{"session", session.value}, {"message", std::move(message)}},
                  [this, workspace, session](SupervisorReply reply) {
                      if (reply.ok ||
                          reply.error_code !=
                              static_cast<int>(protocol::AppCode::UnknownSession)) {
                          return;
                      }
                      enqueue([this, workspace, session] {
                          recover_unknown_session(workspace, session);
                      });
                  });
    }

    // `/image [<source>|clear]`. Staging is per session: the TUI can switch
    // sessions, and an attachment must never leak into another transcript.
    // Local paths load synchronously; http(s) URLs fetch on a tracked worker so
    // the FTXUI thread never blocks on the network.
    void image_command(const std::string& args) {
        SessionUiState* state = model_.ensureActiveSession();
        if (state == nullptr) {
            model_.pushNotice("image: no active session");
            return;
        }
        if (args.empty()) {
            list_staged_images(*state);
            return;
        }
        if (args == "clear") {
            const auto staged = staged_images_.find(state->id);
            const std::size_t count =
                staged == staged_images_.end() ? 0 : staged->second.size();
            if (staged != staged_images_.end()) {
                staged_images_.erase(staged);
            }
            if (count == 0) {
                append_system_entry(model_, *state, "no staged images to clear");
                return;
            }
            append_system_entry(model_, *state,
                                "cleared " + std::to_string(count) +
                                    (count == 1 ? " staged image" : " staged images"));
            return;
        }
        const std::string source = unquote_path(args);
        if (source.empty()) {
            append_system_entry(model_, *state, "usage: /image <path|url> | /image clear");
            return;
        }
        if (is_remote_image_source(source)) {
            start_image_fetch(*state, source);
            return;
        }
        attach_staged_image(*state, source);
    }

    void list_staged_images(SessionUiState& state) {
        const auto staged = staged_images_.find(state.id);
        if (staged == staged_images_.end() || staged->second.empty()) {
            append_system_entry(model_, state, "usage: /image <path|url> | /image clear");
            return;
        }
        append_system_entry(model_, state, "staged for your next prompt:");
        for (const StagedImage& image : staged->second) {
            append_system_entry(model_, state, "  " + image.display + " (" +
                                                    image.media_type + ", " +
                                                    format_image_size(image.bytes) + ")");
        }
    }

    // Local path: validate + encode immediately (so a missing or unsupported
    // file is reported now, not at submit time), then stage it.
    void attach_staged_image(SessionUiState& state, const std::string& source) {
        const PromptImageLimits limits{};
        std::string             reason;
        std::optional<LoadedImageSource> loaded = load_image_source(
            source, workspace_root_of(state.workspace), limits, reason);
        if (!loaded.has_value()) {
            append_system_entry(model_, state,
                                "image not attached: " + source + " (" + reason + ")");
            return;
        }
        stage_loaded_image(state, std::move(*loaded));
    }

    // URL: fetch off the UI thread, then marshal the result back through
    // `enqueue` and re-resolve the session by id. A session that disappeared
    // (closed, deleted, evicted) drops the result silently.
    void start_image_fetch(SessionUiState& state, const std::string& url) {
        const SessionId session = state.id;
        const std::filesystem::path root = workspace_root_of(state.workspace);
        append_system_entry(model_, state, "fetching image: " + url + " ...");
        image_fetches_.emplace_back([this, session, url, root]() mutable {
            const PromptImageLimits limits{};
            std::string             reason;
            std::optional<LoadedImageSource> loaded = load_image_source(
                url, root, limits, reason, [this] {
                    return image_fetch_cancel_.load(std::memory_order_relaxed);
                });
            // The destructor joins us after setting the flag; never touch `this`
            // (via `enqueue` or otherwise) once cancellation is requested.
            if (image_fetch_cancel_.load(std::memory_order_relaxed)) {
                return;
            }
            enqueue([this, session, url, loaded = std::move(loaded),
                     reason = std::move(reason)]() mutable {
                SessionUiState* target = model_.session(session);
                if (target == nullptr) {
                    return;
                }
                if (!loaded.has_value()) {
                    append_system_entry(model_, *target,
                                        "image not attached: " + url + " (" + reason + ")");
                    return;
                }
                stage_loaded_image(*target, std::move(*loaded));
            });
        });
    }

    // Shared staging checks for a loaded source: dedupe by display, 4-image cap,
    // then the 3 MiB encoded-total cap (the loader already enforced the 2 MiB
    // per-image cap). Runs on the UI thread only.
    void stage_loaded_image(SessionUiState& state, LoadedImageSource loaded) {
        const PromptImageLimits limits{};
        std::vector<StagedImage>& staged = staged_images_[state.id];
        std::string display = std::move(loaded.display);
        const auto reject = [&](const std::string& reason) {
            append_system_entry(model_, state,
                                "image not attached: " + display + " (" + reason + ")");
        };

        if (std::any_of(staged.begin(), staged.end(), [&display](const StagedImage& image) {
                return image.display == display;
            })) {
            append_system_entry(model_, state, "already staged: " + display);
            return;
        }
        if (staged.size() >= limits.max_images) {
            reject("already " + std::to_string(limits.max_images) +
                   " images staged for the next prompt");
            return;
        }
        std::size_t staged_encoded = 0;
        for (const StagedImage& image : staged) {
            staged_encoded += image.data.size();
        }
        if (staged_encoded + loaded.image.data.size() > limits.max_total_encoded_bytes) {
            reject("staged images would exceed the " +
                   std::to_string(limits.max_total_encoded_bytes / (1024u * 1024u)) +
                   " MiB limit");
            return;
        }

        const std::string media_type = loaded.image.media_type;
        const std::size_t bytes = loaded.image.bytes;
        staged.push_back(
            StagedImage{display, media_type, std::move(loaded.image.data), bytes});
        append_system_entry(model_, state,
                            "image attached: " + display + " (" + media_type + ", " +
                                format_image_size(bytes) +
                                ") - sent with your next prompt; type a prompt when ready");
    }

    std::filesystem::path workspace_root_of(const WorkspaceId& workspace) const {
        const auto modeled = model_.workspaces.find(workspace);
        if (modeled != model_.workspaces.end() && !modeled->second.cwd.empty()) {
            return std::filesystem::path{modeled->second.cwd};
        }
        return std::filesystem::current_path();
    }

    void submit_to(const WorkspaceId& workspace, std::string method, nlohmann::json params,
                   SupervisorConnection::ReplyFn reply) {
        ++submitted_method_counts_[method];
        last_method_params_[method] = params;
        // Test seam (46-D7): a canned reply installed for this method short-
        // circuits the connection, so the resume/prompt reply terminals are
        // drivable without a live daemon. Production installs none.
        const auto canned = method_replies_.find(method);
        if (canned != method_replies_.end()) {
            if (reply) {
                reply(canned->second);
            }
            return;
        }
        const auto connection = connections_.find(workspace);
        if (connection == connections_.end()) {
            if (reply) {
                reply(SupervisorReply{false, {}, 0, "no supervisor connection"});
            }
            return;
        }
        connection->second->submit(std::move(method), std::move(params), std::move(reply));
    }

    WorkspaceId workspace_of(const SessionId& session) const {
        const auto state = model_.sessions.find(session);
        if (state != model_.sessions.end()) {
            return state->second.workspace;
        }
        return model_.activeWorkspaceId;
    }

    void drain() {
        std::deque<std::function<void()>> actions;
        {
            const std::lock_guard lock(action_mutex_);
            actions.swap(actions_);
        }
        for (auto& action : actions) {
            action();
        }
        const auto now = std::chrono::steady_clock::now();
        std::chrono::milliseconds delta =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tick_);
        if (delta > kMaxFrameDelta) {
            delta = kMaxFrameDelta;
        }
        last_tick_ = now;
        adapter_.onTick(now, delta);
        tick_presence();
        for (auto& [id, session] : model_.sessions) {
            if (session.esc_arm != EscArm::Armed) {
                continue;
            }
            const bool expired =
                session.esc_armed_at.has_value() &&
                now - *session.esc_armed_at >= kEscArmTimeout;
            // An idle rewind arm is valid while the agent is idle; only an
            // interrupt arm requires an active turn to stay armed.
            if (expired ||
                (!session.esc_arm_opens_rewind && !is_active_state(session.agent_state))) {
                session.esc_arm = EscArm::Disarmed;
                session.esc_arm_opens_rewind = false;
                session.esc_armed_at.reset();
                model_.dirty.mark(id, UiDirtyFlag::Input);
            }
        }
        // 51-D4.3: the switcher's delete arm expires on the same tick.
        if (model_.switcher.delete_arm == EscArm::Armed &&
            model_.switcher.delete_armed_at.has_value() &&
            now - *model_.switcher.delete_armed_at >= kEscArmTimeout) {
            model_.switcher.disarm_delete();
            model_.dirty.markAggregate();
        }
        animation_active_.store(model_.aggregate.flash.isFlashing() ||
                                model_.has_streaming_reasoning() ||
                                model_.active_session_working());
        // 97-D3/97-I12: every dispatch batch ends by opening the viewed
        // session's queued prompt if the mode now allows it.
        model_.openPendingPermissionIfAny();
    }

    SessionUiState* active() {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr) {
            return nullptr;
        }
        return model_.session(workspace->activeSessionId());
    }

    // RB-12: true while an input-blocking modal owns the keyboard. The
    // permission dialog and the exit prompt resolve on a bare keystroke; the
    // switcher and the context overlay capture every key while they are up.
    // Printable input must never reach the composer in any of these states.
    [[nodiscard]] bool modal_owns_input() const {
        return model_.exitConfirm.open || model_.dialog.open ||
               (model_.mode == UiMode::Context && model_.context.open) ||
               model_.mode == UiMode::Dashboard || model_.mode == UiMode::Switcher ||
               model_.mode == UiMode::Rewind || model_.mode == UiMode::RewindAction ||
               (model_.mode == UiMode::ModelPicker && model_.model_picker.visible);
    }

    // RB-12: composer snapshot taken when a modal opens, restored when it
    // closes. Text typed before the modal opened survives; anything that
    // reached the composer while the modal was up is discarded.
    void capture_modal_composer() {
        if (modal_composer_snapshot_.has_value()) {
            return;
        }
        SessionUiState* state = active();
        if (state == nullptr) {
            return;
        }
        modal_composer_snapshot_ =
            ModalComposerSnapshot{state->id, state->input, state->command_hints,
                                  state->command_hint_selected};
    }

    void release_modal_composer() {
        if (!modal_composer_snapshot_.has_value()) {
            return;
        }
        ModalComposerSnapshot snapshot = std::move(*modal_composer_snapshot_);
        modal_composer_snapshot_.reset();
        // RB-12: the keystroke that closed the modal is consumed by the modal,
        // but a paste/burst continues after it. Anchor a short wall-clock window
        // at the close instant so the tail is dropped; because it expires by
        // time (not by a render), it can never leave the composer deaf (RB-18).
        modal_closed_at_ = std::chrono::steady_clock::now();
        SessionUiState* state = model_.session(snapshot.session);
        if (state == nullptr) {
            return;
        }
        state->input = std::move(snapshot.input);
        state->command_hints = std::move(snapshot.command_hints);
        state->command_hint_selected = snapshot.command_hint_selected;
        model_.dirty.mark(state->id, UiDirtyFlag::Input);
    }

    void sync_modal_composer() {
        if (modal_owns_input()) {
            capture_modal_composer();
        } else {
            release_modal_composer();
        }
    }

    // RB-12/RB-18: true only during the short window after a modal closed in
    // which the tail of the resolving burst may still arrive.
    [[nodiscard]] bool modal_tail_suppression_active() const {
        if (!modal_closed_at_.has_value()) {
            return false;
        }
        return std::chrono::steady_clock::now() - *modal_closed_at_ < kModalTailWindow;
    }

    void new_session() {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace != nullptr) {
            create_session(workspace->id, std::string{});
        }
    }

    // 16 §4.4 follow-up: when the daemon hosting the active workspace stops,
    // keep the user on that workspace's stopped screen instead of switching
    // projects behind their back. Enter here is the explicit restart gesture.
    void restart_stopped_workspace() {
        if (!model_.stoppedWorkspace.has_value()) {
            return;
        }
        const UiModel::StoppedWorkspace stopped = *model_.stoppedWorkspace;
        model_.stoppedWorkspace.reset();
        model_.activeWorkspaceId = stopped.id;
        ensure_workspace_running(stopped.id, stopped.session);
        push_notice("restarting " + stopped.label);
        model_.dirty.markAggregate();
    }

    // `/new <dir>`: create a session in the daemon rooted at another directory.
    // The target resolves against the active workspace root (or the process cwd
    // when no workspace is modeled). `$HOME` and sensitive system roots are
    // refused exactly like daemon startup. An unregistered directory gets a
    // workspace row here; the ensure worker spawns/attaches its daemon off the
    // UI thread, and the create waits for the link to report `Attached`.
    void new_session_in(const std::string& arg) {
        WorkspaceModel* active = model_.activeWorkspace();
        std::filesystem::path base;
        if (active != nullptr && !active->cwd.empty()) {
            base = std::filesystem::path{active->cwd};
        } else {
            std::error_code cwd_error;
            base = std::filesystem::current_path(cwd_error);
            if (cwd_error) {
                push_notice("new session: cannot resolve the current directory");
                return;
            }
        }
        const char*                 home_env = std::getenv("HOME");
        const std::filesystem::path home =
            home_env != nullptr ? std::filesystem::path{home_env} : std::filesystem::path{};

        std::filesystem::path target;
        if (const std::optional<std::string> refusal =
                resolve_session_directory(arg, base, home, target);
            refusal.has_value()) {
            push_notice("new session: " + *refusal);
            return;
        }

        if (options_.registry == nullptr) {
            push_notice("new session: workspace registry is unavailable");
            return;
        }
        std::optional<WorkspaceRecord> row;
        try {
            row = options_.registry->findByCanonicalPath(target);
            if (!row.has_value()) {
                row = options_.registry->registerWorkspace(target, target.filename().string());
            }
        } catch (const std::exception& error) {
            push_notice("new session: " + std::string{error.what()});
            return;
        }
        if (!row.has_value()) {
            push_notice("new session: cannot register " + target.string());
            return;
        }

        const WorkspaceId workspace{row->id.value};
        const auto        connection = connections_.find(workspace);
        if (connection != connections_.end() &&
            connection->second->state() == SupervisorLinkState::Attached) {
            create_session(workspace, std::string{});
            return;
        }
        // The link may be connecting, dead, or not modeled yet. Queue the
        // create for the `Attached` transition; `ensure_workspace_running`
        // coalesces with any spawn already in flight for this workspace.
        pending_new_session_.insert(workspace);
        ensure_workspace_running(workspace, SessionId{});
    }

    int edit_export_file(const std::filesystem::path& file) {
        if (screen_ == nullptr) {
            return -1;
        }
        int status = -1;
        // 66-D9: the forked `$EDITOR` cannot parse bracketed-paste markers, so
        // DECRST 2004 for its lifetime and re-arm DECSET after.
        BracketedPasteSuspension paste_suspended(terminal_);
        screen_->WithRestoredIO(
            [&status, &file] { status = run_editor(file, editor_from_environment()); })();
        return status;
    }

    // 46-D13: hands the composer to $EDITOR and copies the result back. The
    // terminal is restored for the child; a non-zero status leaves the draft
    // untouched and surfaces a notice.
    void edit_prompt(SessionUiState& state) {
        if (screen_ == nullptr && !with_restored_io_) {
            push_notice("editor unavailable");
            return;
        }
        std::optional<std::string> edited;
        std::string                error;
        // 86-A8: show the editor the full text, not the chip placeholders.
        const auto run = [&] {
            edited = edit_text_in_editor(state.input.expand_paste_chips(), error);
        };
        // 66-D9: suspend bracketed paste across the fork, re-arm after it exits.
        BracketedPasteSuspension paste_suspended(terminal_);
        if (with_restored_io_) {
            with_restored_io_(run);
        } else {
            screen_->WithRestoredIO(run)();
        }
        if (!edited.has_value()) {
            push_notice(error.empty() ? std::string("editor failed") : error);
            return;
        }
        state.input.draft = *edited;
        state.input.cursor = state.input.draft.size();
        // 86-A8: the edited result is plain text; drop the chip registry with it.
        state.input.clear_paste_chips();
        state.hints_dismissed = false;
        refresh_hints(state);
        model_.dirty.mark(state.id, UiDirtyFlag::Input);
    }

    // /export: reads the active session's durable event log from the workspace
    // store, renders markdown, writes it under the workspace root, and optionally
    // opens the editor with the terminal temporarily restored.
    std::string export_session(const std::string& args) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            return "export: no active session";
        }
        if (workspace->cwd.empty()) {
            return "export: workspace path is unavailable";
        }
        const ExportRequest request = parse_export_request(args);
        if (!request.error.empty()) {
            return "export: " + request.error;
        }

        const std::filesystem::path root{workspace->cwd};
        const SessionStorePaths     store_paths = locate_session_store(root);
        PersistenceConfig           config;
        config.workspace_root  = root;
        config.db_path         = store_paths.db_path;
        config.lock_path       = store_paths.lock_path;
        config.store_lock_path = store_paths.store_lock_path;
        config.boot_id         = BootId{"export"};

        const SessionId                session = workspace->activeSessionId();
        std::optional<SessionHeader>   header;
        EventRange                     events;
        try {
            std::unique_ptr<SessionPersistence> store = SessionPersistence::openReadOnly(config);
            header = store->load(session);
            if (header.has_value()) {
                events = store->read(session);
            }
        } catch (const std::exception& error) {
            return std::string{"export: cannot read session log: "} + error.what();
        }
        if (!header.has_value()) {
            return "export: unknown session " + session.value;
        }

        std::filesystem::path output;
        try {
            LocalEnvironment environment{root};
            output = resolve_export_path(environment, request.path, header->title,
                                         std::time(nullptr));
        } catch (const std::exception& error) {
            return std::string{"export: "} + error.what();
        }

        const std::string markdown = render_session_markdown(*header, events);
        if (!write_export_file(output, markdown)) {
            return "export: cannot write " + output.string();
        }

        std::error_code       relative_error;
        const std::filesystem::path shown = std::filesystem::relative(output, root, relative_error);
        std::string           result = "exported session to " +
                                       (relative_error ? output.string() : shown.string());
        if (request.edit) {
            const int status = edit_export_file(output);
            if (status != 0) {
                result += " (editor exited with status " + std::to_string(status) + ")";
            } else {
                result += " (edited)";
            }
        }
        return result;
    }

    // `/copy [last|all|selection]`: copy transcript text through OSC 52. The
    // transcript comes from the in-memory model so it also works for a live
    // streaming reply; `selection` reuses the last mouse selection (or the
    // current FTXUI selection when one is still rendered).
    void copy_command(const std::string& args) {
        SessionUiState* state = active();
        if (state == nullptr) {
            state = model_.workspaces.empty() ? &model_.pendingComposer
                                              : model_.ensureActiveSession();
        }
        if (state == nullptr) {
            model_.pushNotice("copy: no active session");
            model_.dirty.markAggregate();
            return;
        }
        const std::string mode = ascii_lower(trim_command_arg(args));
        std::string       text;
        std::string       label;
        if (mode.empty() || mode == "last") {
            for (auto it = state->conversation.entries.rbegin();
                 it != state->conversation.entries.rend(); ++it) {
                if (it->role == ConversationRole::Assistant && !it->text.empty()) {
                    text = it->text;
                    break;
                }
            }
            label = "last reply";
        } else if (mode == "all") {
            for (const ConversationEntry& entry : state->conversation.entries) {
                if (entry.text.empty()) {
                    continue;
                }
                if (!text.empty()) {
                    text += "\n\n";
                }
                switch (entry.role) {
                    case ConversationRole::User:
                        text += "User:\n";
                        break;
                    case ConversationRole::Assistant:
                        text += "Assistant:\n";
                        break;
                    case ConversationRole::Tool:
                        text += "Tool" +
                                (entry.tool_name.empty() ? std::string{}
                                                         : " " + entry.tool_name) +
                                ":\n";
                        break;
                    case ConversationRole::System:
                    case ConversationRole::Notice:
                    case ConversationRole::TurnError:
                        text += "System:\n";
                        break;
                    case ConversationRole::Context:
                        text += "Context:\n";
                        break;
                    case ConversationRole::Reasoning:
                        text += "Reasoning:\n";
                        break;
                }
                text += entry.text;
            }
            label = "transcript";
        } else if (mode == "selection") {
            if (screen_ != nullptr) {
                text = screen_->GetSelection();
            }
            if (text.empty()) {
                text = last_selection_text_;
            }
            label = "selection";
        } else {
            append_system_entry(model_, *state, "usage: /copy [last|all|selection]");
            return;
        }
        if (text.empty()) {
            append_system_entry(model_, *state, "copy: nothing to copy");
            return;
        }
        if (!copy_to_clipboard(text)) {
            append_system_entry(model_, *state, "copy: clipboard unavailable");
            return;
        }
        append_system_entry(model_, *state,
                            "copied " + label + " (" + std::to_string(text.size()) +
                                " bytes)");
    }

    SessionUiState* active_session_of(const WorkspaceId& id) {
        const auto it = model_.workspaces.find(id);
        if (it == model_.workspaces.end()) {
            return nullptr;
        }
        return model_.session(it->second.activeSessionId());
    }

    void request_skills(const std::string& args) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            return;
        }
        const WorkspaceId id = workspace->id;
        const std::string trimmed = trim_command_arg(args);
        if (trimmed.rfind("--show", 0) == 0) {
            const std::string name = trim_command_arg(trimmed.substr(6));
            if (name.empty()) {
                if (SessionUiState* state = model_.session(workspace->activeSessionId());
                    state != nullptr) {
                    append_system_entry(model_, *state, "usage: /skills --show <name>");
                }
                return;
            }
            submit_to(id, std::string(protocol::method::kSkillsShow),
                      nlohmann::json{{"name", name}},
                      [this, id, name](SupervisorReply reply) {
                          enqueue([this, id, name, reply = std::move(reply)] {
                              append_skill_detail(id, name, reply);
                          });
                      });
            return;
        }
        submit_to(id, std::string(protocol::method::kSkillsList), nlohmann::json::object(),
                  [this, id](SupervisorReply reply) {
                      enqueue([this, id, reply = std::move(reply)] {
                          append_skills_reply(id, reply);
                      });
                  });
    }

    void append_skills_reply(const WorkspaceId& id, const SupervisorReply& reply) {
        SessionUiState* state = active_session_of(id);
        if (state == nullptr) {
            return;
        }
        if (!reply.ok) {
            append_system_entry(model_, *state,
                                "skills: " + (reply.error.empty() ? std::string{"request failed"}
                                                                  : reply.error));
            return;
        }
        append_system_entry(model_, *state, format_skills_listing(reply.result));
    }

    void append_skill_detail(const WorkspaceId& id, const std::string& name,
                             const SupervisorReply& reply) {
        SessionUiState* state = active_session_of(id);
        if (state == nullptr) {
            return;
        }
        if (!reply.ok) {
            append_system_entry(model_, *state, "skills: unknown skill '" + name + "'");
            return;
        }
        append_system_entry(model_, *state, format_skill_detail(reply.result));
    }

    // 45-D6: `/mcp` issues `mcp.status` unconditionally (session-less) and
    // routes the block to the active session, else the notice ring. A daemon
    // that cannot serve the method disables the surface for the rest of the
    // process (45-F19: no retry loop).
    void request_mcp() {
        if (mcp_disabled_) {
            model_.pushNotice(*mcp_unavailable_notice(
                static_cast<int>(protocol::RpcCode::MethodNotFound)));
            model_.dirty.markAggregate();
            return;
        }
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr) {
            model_.pushNotice("mcp: no active workspace");
            model_.dirty.markAggregate();
            return;
        }
        const WorkspaceId id = workspace->id;
        submit_to(id, std::string(protocol::method::kMcpStatus), nlohmann::json::object(),
                  [this, id](SupervisorReply reply) {
                      enqueue([this, id, reply = std::move(reply)]() mutable {
                          if (model_.workspaces.count(id) == 0) {
                              return;
                          }
                          std::string block;
                          if (reply.ok) {
                              block = format_mcp_block(reply.result);
                          } else if (std::optional<std::string> notice =
                                         mcp_unavailable_notice(reply.error_code)) {
                              mcp_disabled_ = true;
                              block = std::move(*notice);
                          } else {
                              block = "mcp: " + (reply.error.empty()
                                                     ? std::string{"request failed"}
                                                     : reply.error);
                          }
                          if (SessionUiState* state = model_.ensureActiveSession()) {
                              append_system_entry(model_, *state, std::move(block));
                          } else {
                              model_.pushNotice(std::move(block));
                              model_.dirty.markAggregate();
                          }
                      });
                  });
    }

    void set_preferred_agent(std::string id) {
        preferred_agent_ = std::move(id);
        if (SessionUiState* state = active()) {
            state->status.pending_agent = preferred_agent_;
            model_.dirty.mark(state->id, UiDirtyFlag::Status);
        }
        model_.dirty.markAggregate();
    }

    void submit_agent(const WorkspaceId& workspace, std::string method, nlohmann::json params,
                      SupervisorConnection::ReplyFn reply) {
        if (!agent_replies_installed_) {
            submit_to(workspace, std::move(method), std::move(params), std::move(reply));
            return;
        }
        const bool list = method == protocol::method::kAgentList;
        SupervisorReply canned;
        canned.ok         = (list ? agent_list_error_ : agent_select_error_) == 0;
        canned.result     = list ? agent_list_reply_ : agent_select_reply_;
        canned.error_code = list ? agent_list_error_ : agent_select_error_;
        canned.error      = canned.ok ? std::string{} : "stubbed error";
        reply(std::move(canned));
    }

    // 45-D9: cycles `preferred_agent_`; issues `agent.select` ONLY when the
    // daemon's `can_select` is true (45-D9.5), never a local blank predicate.
    void cycle_agent(int delta) {
        if (agents_disabled_) {
            model_.pushNotice(agent_no_agents_notice());
            model_.dirty.markAggregate();
            return;
        }
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->id.value.empty()) {
            return;
        }
        SessionUiState* state   = active();
        const SessionId session = state != nullptr ? state->id : SessionId{};
        nlohmann::json  params  = nlohmann::json::object();
        if (!session.value.empty()) {
            params["session"] = session.value;
        }
        const WorkspaceId id = workspace->id;
        submit_agent(id, std::string(protocol::method::kAgentList), std::move(params),
                     [this, id, session, delta](SupervisorReply reply) {
                         enqueue([this, id, session, delta, reply = std::move(reply)]() mutable {
                             on_agent_list_reply(id, session, delta, std::move(reply));
                         });
                     });
    }

    void on_agent_list_reply(const WorkspaceId& workspace, const SessionId& session, int delta,
                             SupervisorReply reply) {
        if (model_.workspaces.count(workspace) == 0) {
            return;
        }
        if (!reply.ok) {
            if (agent_unavailable_notice(reply.error_code).has_value()) {
                agents_disabled_ = true;
                model_.pushNotice(agent_no_agents_notice());
                model_.dirty.markAggregate();
                return;
            }
            model_.pushNotice("agents: " + (reply.error.empty() ? std::string{"request failed"}
                                                                : reply.error));
            model_.dirty.markAggregate();
            return;
        }
        const std::vector<AgentListEntry> entries   = parse_agent_entries(reply.result);
        const std::string                 active_id = reply.result.value("active", std::string{});
        if (entries.empty()) {
            if (!agent_empty_noticed_) {
                agent_empty_noticed_ = true;
                model_.pushNotice(agent_no_agents_notice());
                model_.dirty.markAggregate();
            }
            return;
        }
        if (SessionUiState* state = model_.session(session)) {
            state->status.agent = active_id;
            model_.dirty.mark(state->id, UiDirtyFlag::Status);
        }
        const std::string base = preferred_agent_.empty() ? active_id : preferred_agent_;
        const std::string next = next_agent_id(entries, base, delta);
        bool              any_can_select = false;
        bool              has_other      = false;
        for (const AgentListEntry& entry : entries) {
            any_can_select = any_can_select || entry.can_select;
            has_other      = has_other || entry.id != active_id;
        }
        if (any_can_select) {
            if (session.value.empty()) {
                set_preferred_agent(next);
                return;
            }
            submit_agent(workspace, std::string(protocol::method::kAgentSelect),
                         nlohmann::json{{"session", session.value}, {"agent", next}},
                         [this, workspace, session, next](SupervisorReply select_reply) {
                             enqueue([this, workspace, session, next,
                                      select_reply = std::move(select_reply)]() mutable {
                                 on_agent_select_reply(workspace, session, next,
                                                       std::move(select_reply));
                             });
                         });
            return;
        }
        if (has_other) {
            set_preferred_agent(next);
            return;
        }
        if (!agent_no_others_noticed_) {
            agent_no_others_noticed_ = true;
            model_.pushNotice(agent_no_others_notice());
            model_.dirty.markAggregate();
        }
    }

    void on_agent_select_reply(const WorkspaceId& workspace, const SessionId& session,
                               const std::string& requested, SupervisorReply reply) {
        if (model_.workspaces.count(workspace) == 0) {
            return;
        }
        if (reply.ok) {
            const std::string active = reply.result.value("agent", requested);
            if (SessionUiState* state = model_.session(session)) {
                state->status.agent = active;
                state->status.pending_agent.clear();
                model_.dirty.mark(state->id, UiDirtyFlag::Status);
            }
            preferred_agent_.clear();
            return;
        }
        if (reply.error_code == static_cast<int>(protocol::AppCode::CompositionFixed)) {
            set_preferred_agent(requested);
            model_.pushNotice(agent_composition_fixed_notice());
            model_.dirty.markAggregate();
            return;
        }
        if (reply.error_code == static_cast<int>(protocol::AppCode::UnknownSession)) {
            enqueue([this, workspace, session] { recover_unknown_session(workspace, session); });
            return;
        }
        if (agent_unavailable_notice(reply.error_code).has_value()) {
            agents_disabled_ = true;
            set_preferred_agent(requested);
            model_.pushNotice(agent_no_agents_notice());
            model_.dirty.markAggregate();
            return;
        }
        model_.pushNotice("agents: " + (reply.error.empty() ? std::string{"request failed"}
                                                            : reply.error));
        model_.dirty.markAggregate();
    }

    // 45-D7: `/status` renders local lines plus the per-tool and per-server
    // block from `context.show` when a session exists; otherwise local lines
    // with a `(no session)` note go to the notice ring.
    void request_status() {
        WorkspaceModel* workspace = model_.activeWorkspace();
        StatusBlockInputs inputs;
        inputs.version = options_.version;
        inputs.model = effective_model(options_.config);
        if (workspace != nullptr) {
            inputs.daemon = workspace->daemonStatus;
            inputs.workspace_title = workspace->title;
        }
        SessionUiState* state = model_.ensureActiveSession();
        if (state == nullptr || workspace == nullptr) {
            model_.pushNotice(format_status_block(inputs));
            model_.dirty.markAggregate();
            return;
        }
        inputs.has_session = true;
        inputs.api_state = state->status.api_state;
        inputs.last_error = state->status.last_error;
        const WorkspaceId id = workspace->id;
        const SessionId   session = state->id;
        submit_to(id, std::string(protocol::method::kContextShow),
                  nlohmann::json{{"session", session.value}},
                  [this, id, session, inputs](SupervisorReply reply) mutable {
                      ContextSnapshot snapshot;
                      const bool loaded = reply.ok && parse_context_snapshot(reply.result, snapshot);
                      enqueue([this, id, session, inputs = std::move(inputs), loaded,
                               snapshot = std::move(snapshot)]() mutable {
                          if (model_.workspaces.count(id) == 0) {
                              return;
                          }
                          SessionUiState* target = model_.session(session);
                          if (target == nullptr) {
                              return;
                          }
                          if (loaded) {
                              inputs.snapshot = &snapshot;
                          }
                          append_system_entry(model_, *target, format_status_block(inputs));
                      });
                  });
    }

    void request_sandbox(const std::string& args) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            model_.pushNotice("sandbox: no active session");
            model_.dirty.markAggregate();
            return;
        }
        const SessionId session = workspace->activeSessionId();
        const auto append = [this, session](std::string text) {
            enqueue([this, session, text = std::move(text)]() mutable {
                if (SessionUiState* state = model_.session(session); state != nullptr) {
                    append_system_entry(model_, *state, std::move(text));
                }
            });
        };
        if (!args.empty()) {
            nlohmann::json params{{"session", session.value}};
            for (const std::string& token : split_ws(args)) {
                if (token == "read-only" || token == "workspace-write" ||
                    token == "danger-full-access" ||
                    (token == "workspace" || token == "unrestricted")) {
                    params["mode"] = token == "workspace"       ? "workspace-write"
                                     : token == "unrestricted" ? "danger-full-access"
                                                              : token;
                } else if (token == "ask" || token == "never") {
                    params["policy"] = token;
                } else if (token.starts_with("preset=")) {
                    params["preset"] = token.substr(7);
                } else {
                    append("sandbox: unknown argument '" + token +
                           "' (mode, policy, or preset=NAME)");
                    return;
                }
            }
            submit_to(workspace->id, std::string(protocol::method::kSandboxSet),
                      std::move(params), [append](SupervisorReply reply) {
                          if (!reply.ok) {
                              append("sandbox: " +
                                     (reply.error.empty() ? std::string{"request failed"}
                                                          : reply.error));
                              return;
                          }
                          append("sandbox: mode=" + reply.result.value("mode", std::string{}) +
                                 " policy=" + reply.result.value("policy", std::string{}));
                      });
            return;
        }
        submit_to(workspace->id, std::string(protocol::method::kSandboxGet),
                  nlohmann::json{{"session", session.value}},
                  [append](SupervisorReply reply) {
                      if (!reply.ok) {
                          append("sandbox: " +
                                 (reply.error.empty() ? std::string{"request failed"}
                                                      : reply.error));
                          return;
                      }
                      append("sandbox: mode=" + reply.result.value("mode", std::string{}) +
                             " policy=" + reply.result.value("policy", std::string{}) +
                             " backend=" + reply.result.value("backend", std::string{}) +
                             " (" + reply.result.value("enforcement", std::string{}) + ")");
                  });
    }

    // A read-only deployment (or max_mode) must never be widened by the cycle.
    [[nodiscard]] bool workspace_write_allowed() const {
        const std::string& max = options_.config.sandbox.max_mode;
        if (!max.empty()) {
            return max != "read-only";
        }
        return options_.config.sandbox.mode != "read-only" &&
               options_.config.agent.sandbox != "read-only";
    }

    // The deployment baseline before the daemon's sandbox.get reply/events land.
    [[nodiscard]] std::string default_sandbox_mode() const {
        if (options_.config.sandbox.mode == "read-only" ||
            options_.config.agent.sandbox == "read-only") {
            return "read-only";
        }
        if (options_.config.sandbox.mode == "danger-full-access" ||
            options_.config.agent.sandbox == "unrestricted") {
            return "danger-full-access";
        }
        return "workspace-write";
    }

    // Shift+Tab: build -> plan -> read-only -> build. Only safe modes are in
    // the cycle; danger-full-access is never entered implicitly, and a
    // read-only deployment toggles only plan/read-only.
    void cycle_permission_mode() {
        WorkspaceModel* workspace = model_.activeWorkspace();
        SessionUiState* state     = active();
        if (workspace == nullptr || state == nullptr ||
            workspace->activeSessionId().value.empty()) {
            push_notice("permission mode: no active session");
            model_.dirty.markAggregate();
            return;
        }
        const WorkspaceId id      = workspace->id;
        const SessionId   session = state->id;
        if (state->status.sandbox_mode.empty()) {
            state->status.sandbox_mode = default_sandbox_mode();
        }
        const PermissionMode current =
            permission_mode_from(state->status.plan_active, state->status.sandbox_mode);
        const bool allow_write = workspace_write_allowed();
        const PermissionMode next = next_permission_mode(current, allow_write);
        const bool old_plan       = state->status.plan_active;
        const std::string old_sandbox = state->status.sandbox_mode;
        const bool plan       = next == PermissionMode::Plan;
        std::string sandbox;
        if (next == PermissionMode::ReadOnly) {
            sandbox = "read-only";
        } else if (next == PermissionMode::Build) {
            sandbox = "workspace-write";
        } else {
            sandbox = allow_write ? "workspace-write" : "read-only";
        }

        state->status.plan_active  = plan;
        state->status.sandbox_mode = sandbox;
        model_.dirty.mark(session, UiDirtyFlag::Status);
        model_.dirty.markAggregate();

        if (plan != old_plan) {
            submit_to(id, std::string(protocol::method::kSessionSetMode),
                      nlohmann::json{{"session", session.value}, {"active", plan}},
                      [this, session, plan, old_plan](SupervisorReply reply) {
                          enqueue([this, session, plan, old_plan,
                                   reply = std::move(reply)]() mutable {
                              SessionUiState* target = model_.session(session);
                              if (target == nullptr) {
                                  return;
                              }
                              if (!reply.ok) {
                                  target->status.plan_active = old_plan;
                                  model_.pushNotice("permission mode: " +
                                                    (reply.error.empty()
                                                         ? std::string{"request failed"}
                                                         : reply.error));
                                  model_.dirty.mark(session, UiDirtyFlag::Status);
                                  model_.dirty.markAggregate();
                                  return;
                              }
                              if (reply.result.is_object()) {
                                  target->status.plan_active =
                                      reply.result.value("active", plan);
                              }
                              model_.dirty.mark(session, UiDirtyFlag::Status);
                          });
                      });
        }
        if (sandbox != old_sandbox) {
            submit_to(id, std::string(protocol::method::kSandboxSet),
                      nlohmann::json{{"session", session.value}, {"mode", sandbox}},
                      [this, session, old_sandbox](SupervisorReply reply) {
                          enqueue([this, session, old_sandbox,
                                   reply = std::move(reply)]() mutable {
                              SessionUiState* target = model_.session(session);
                              if (target == nullptr) {
                                  return;
                              }
                              if (!reply.ok) {
                                  target->status.sandbox_mode = old_sandbox;
                                  model_.pushNotice("permission mode: " +
                                                    (reply.error.empty()
                                                         ? std::string{"request failed"}
                                                         : reply.error));
                                  model_.dirty.mark(session, UiDirtyFlag::Status);
                                  model_.dirty.markAggregate();
                                  return;
                              }
                              if (reply.result.is_object()) {
                                  const std::string mode =
                                      reply.result.value("mode", std::string{});
                                  if (!mode.empty()) {
                                      target->status.sandbox_mode = mode;
                                  }
                                  const std::string policy =
                                      reply.result.value("policy", std::string{});
                                  if (!policy.empty()) {
                                      target->status.approval_policy = policy;
                                  }
                              }
                              model_.dirty.mark(session, UiDirtyFlag::Status);
                          });
                      });
        }
    }

    static std::vector<std::string> split_ws(const std::string& text) {
        std::vector<std::string> out;
        std::size_t              start = 0;
        while (start < text.size()) {
            while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) {
                ++start;
            }
            std::size_t end = start;
            while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end]))) {
                ++end;
            }
            if (end > start) {
                out.push_back(text.substr(start, end - start));
            }
            start = end;
        }
        return out;
    }

    void request_handoff(const std::string& args) {
        WorkspaceModel* workspace = model_.activeWorkspace();
        if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
            if (SessionUiState* state = model_.ensureActiveSession(); state != nullptr) {
                append_system_entry(model_, *state, "handoff: no active session");
            }
            return;
        }
        nlohmann::json params{{"session", workspace->activeSessionId().value},
                              {"line", "handoff " + args},
                              {"source", "user"}};
        submit_to(workspace->id, std::string(protocol::method::kCommandInvoke), std::move(params),
                  nullptr);
    }

    bool dispatch_command(const std::string& line) {
        CommandContext context{model_};
        context.session = model_.ensureActiveSession();
        context.request_exit = [this] { requestExit(); };
        context.create_session = [this] { new_session(); };
        context.create_session_in = [this](const std::string& arg) { new_session_in(arg); };
        context.open_model_picker = [this] { open_model_picker(); };
        context.apply_model       = [this](const std::string& name) { apply_model(name); };
        context.compact = [this] {
            WorkspaceModel* workspace = model_.activeWorkspace();
            if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
                return;
            }
            nlohmann::json params{{"session", workspace->activeSessionId().value}};
            submit_to(workspace->id, std::string(protocol::method::kSessionCompact),
                      std::move(params), nullptr);
        };
        context.rename_session = [this](const std::string& title) {
            WorkspaceModel* workspace = model_.activeWorkspace();
            if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
                return;
            }
            const SessionId session = workspace->activeSessionId();
            // 19 §6.1 (M1): the reply surfaces a rejected rename. It runs on the
            // pump thread, so it marshals to the UI thread via enqueue and
            // reuses the ErrorOccurred path, which appends a Role::System entry.
            // Success is silent: session/renamed updates the title via the
            // stream (RN9/RN11).
            submit_to(workspace->id, std::string(protocol::method::kSessionRename),
                      nlohmann::json{{"session", session.value}, {"title", title}},
                      [this, session](SupervisorReply reply) {
                          if (reply.ok) {
                              return;
                          }
                          enqueue([this, session, error = reply.error] {
                              model_.apply(UiEvent{ErrorOccurred{
                                  session, "rename failed: " + error}});
                          });
                      });
        };
        context.export_session = [this](const std::string& args) { return export_session(args); };
        context.skills = [this](const std::string& args) { request_skills(args); };
        context.plan_mode = [this](bool active, const std::string& message) {
            WorkspaceModel* workspace = model_.activeWorkspace();
            if (workspace == nullptr || workspace->activeSessionId().value.empty()) {
                return;
            }
            const WorkspaceId id = workspace->id;
            const SessionId   session = workspace->activeSessionId();
            submit_to(id, std::string(protocol::method::kSessionSetMode),
                      nlohmann::json{{"session", session.value}, {"active", active}},
                      [this, id, session, message](SupervisorReply reply) {
                          enqueue([this, id, session, message,
                                   reply = std::move(reply)]() mutable {
                              if (!reply.ok) {
                                  if (SessionUiState* state = model_.session(session);
                                      state != nullptr) {
                                      append_system_entry(
                                          model_, *state,
                                          "plan: " + (reply.error.empty()
                                                          ? std::string{"request failed"}
                                                          : reply.error));
                                  }
                                  return;
                              }
                              if (reply.result.value("pending", false)) {
                                  model_.pushNotice("plan change queued");
                                  model_.dirty.markAggregate();
                              }
                              if (!message.empty()) {
                                  submit_to(id, std::string(protocol::method::kAgentSteer),
                                            nlohmann::json{{"session", session.value},
                                                           {"message", message}},
                                            nullptr);
                              }
                          });
                      });
        };
        context.context = [this] { open_context(); };
        context.sessions = [this] { open_sessions(); };
        context.fork = [this](const std::string& args) { fork_session(args); };
        context.rewind = [this](const std::string& args) { open_rewind(args); };
        context.subagents = [this] { open_subagents(); };
        context.mcp = [this] { request_mcp(); };
        context.status = [this] { request_status(); };
        context.handoff = [this](const std::string& args) { request_handoff(args); };
        context.sandbox = [this](const std::string& args) { request_sandbox(args); };
        context.image   = [this](const std::string& args) { image_command(args); };
        context.copy    = [this](const std::string& args) { copy_command(args); };
        return registry_.dispatch(line, context);
    }

    // 45-D1/45-D5: the list is navigable only while visible and not Esc-dismissed.
    bool command_list_active(const SessionUiState& state) const {
        return !state.command_hints.empty() && !state.hints_dismissed;
    }

    // 45-D5.2: while `hints_dismissed` is set the list stays hidden; only a
    // command-prefix edit clears the flag (handled by `handle_input`).
    void refresh_hints(SessionUiState& state) {
        state.command_hints.clear();
        state.command_hint_selected = 0;
        refresh_mention_hints(state);
        if (state.hints_dismissed) {
            return;
        }
        const std::string& draft = state.input.draft;
        if (draft.empty() || draft.front() != '/') {
            return;
        }
        const std::string prefix = draft.substr(1);
        if (prefix.find_first_of(" \t") != std::string::npos) {
            return;
        }
        for (const CompletionCandidate& candidate : registry_.complete_candidates(prefix)) {
            state.command_hints.push_back(CommandHint{candidate.command->name,
                                                      command_display_name(*candidate.command),
                                                      candidate.spelling,
                                                      candidate.command->description});
        }
    }

    void ensure_mention_index(const std::filesystem::path& root) {
        const std::string key = root.generic_string();
        if (key.empty()) {
            mention_index_root_.clear();
            mention_index_.clear();
            return;
        }
        if (mention_index_root_ == key) {
            return;
        }
        mention_index_root_ = key;
        mention_index_.clear();
        std::error_code error;
        if (!std::filesystem::is_directory(root, error)) {
            return;
        }
        std::filesystem::recursive_directory_iterator iterator(
            root, std::filesystem::directory_options::skip_permission_denied, error);
        const std::filesystem::recursive_directory_iterator end;
        while (!error && iterator != end && mention_index_.size() < kMentionIndexLimit) {
            const std::filesystem::directory_entry& entry = *iterator;
            const std::string name = entry.path().filename().string();
            std::error_code   type_error;
            const bool        directory = entry.is_directory(type_error);
            if (directory && skip_mention_directory(name)) {
                iterator.disable_recursion_pending();
                iterator.increment(error);
                continue;
            }
            std::string relative = entry.path().lexically_relative(root).generic_string();
            if (!relative.empty() && relative.front() != '.') {
                mention_index_.push_back(MentionFile{std::move(relative), directory});
            }
            iterator.increment(error);
        }
        std::sort(mention_index_.begin(), mention_index_.end(),
                  [](const MentionFile& left, const MentionFile& right) {
                      return left.path < right.path;
                  });
    }

    void refresh_mention_hints(SessionUiState& state) {
        state.mention_hints.clear();
        state.mention_hint_selected = 0;
        if (state.mentions_dismissed) {
            return;
        }
        const std::string& draft = state.input.draft;
        if (!draft.empty() && draft.front() == '/') {
            return;
        }
        const std::optional<MentionQuery> query = mention_query(draft, state.input.cursor);
        if (!query.has_value()) {
            return;
        }
        std::filesystem::path root;
        if (WorkspaceModel* workspace = model_.activeWorkspace();
            workspace != nullptr && !workspace->cwd.empty()) {
            root = workspace->cwd;
        } else {
            std::error_code error;
            root = std::filesystem::current_path(error);
        }
        ensure_mention_index(root);

        const std::string needle = ascii_lower(query->text);
        std::vector<std::pair<int, const MentionFile*>> matches;
        for (const MentionFile& file : mention_index_) {
            const std::string path = ascii_lower(file.path);
            const std::size_t slash = path.find_last_of('/');
            const std::string basename =
                slash == std::string::npos ? path : path.substr(slash + 1);
            int score = -1;
            if (needle.empty()) {
                score = 0;
            } else if (basename.rfind(needle, 0) == 0) {
                score = 0;
            } else if (path.rfind(needle, 0) == 0) {
                score = 1;
            } else if (basename.find(needle) != std::string::npos) {
                score = 2;
            }
            if (score >= 0) {
                matches.emplace_back(score, &file);
            }
        }
        std::stable_sort(matches.begin(), matches.end(),
                         [](const auto& left, const auto& right) {
                             if (left.first != right.first) {
                                 return left.first < right.first;
                             }
                             if (left.second->path.size() != right.second->path.size()) {
                                 return left.second->path.size() < right.second->path.size();
                             }
                             return left.second->path < right.second->path;
                         });
        const std::size_t count = std::min(matches.size(), kMentionHintLimit);
        state.mention_hints.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            state.mention_hints.push_back(
                MentionHint{matches[index].second->path, matches[index].second->directory});
        }
    }

    bool mention_list_active(const SessionUiState& state) const {
        return !state.mention_hints.empty() && !state.mentions_dismissed;
    }

    bool move_mention_selection(SessionUiState& state, int delta) {
        const std::size_t count = state.mention_hints.size();
        if (count == 0) {
            return false;
        }
        const std::size_t current = state.mention_hint_selected % count;
        state.mention_hint_selected =
            delta < 0 ? (current + count - 1) % count : (current + 1) % count;
        return true;
    }

    bool complete_selected_mention(SessionUiState& state) {
        const std::optional<MentionQuery> query =
            mention_query(state.input.draft, state.input.cursor);
        if (!query.has_value() || state.mention_hints.empty()) {
            return false;
        }
        const std::size_t index =
            std::min(state.mention_hint_selected, state.mention_hints.size() - 1);
        const MentionHint& hint = state.mention_hints[index];
        std::string path = hint.path;
        if (hint.directory) {
            path.push_back('/');
        }
        const std::string token = format_mention(path);
        state.input.draft.replace(query->at, state.input.cursor - query->at, token);
        state.input.cursor = query->at + token.size();
        state.mentions_dismissed = true;
        state.mention_hints.clear();
        state.mention_hint_selected = 0;
        model_.dirty.mark(state.id, UiDirtyFlag::Input);
        return true;
    }

    // 45-D1.2: ArrowUp/ArrowDown move the highlight when the list is active.
    // Wraps modulo the list size and never mutates the draft or history.
    bool move_hint_selection(SessionUiState& state, int delta) {
        const std::size_t count = state.command_hints.size();
        if (count == 0) {
            return false;
        }
        const std::size_t current = state.command_hint_selected % count;
        const std::size_t next =
            delta < 0 ? (current + count - 1) % count : (current + 1) % count;
        state.command_hint_selected = next;
        return true;
    }

    // 45-D2.3: Tab completes the selected command with a trailing space and
    // clears the list; it never cycles (45-I3/I4). After Esc the list is hidden,
    // so the matches are recomputed from the bare `/prefix` and index 0 is
    // completed (45-D5.5).
    bool complete_selected_command(SessionUiState& state) {
        if (state.command_hints.empty()) {
            const std::string& draft = state.input.draft;
            if (draft.empty() || draft.front() != '/' ||
                draft.find_first_of(" \t") != std::string::npos) {
                return false;
            }
            const std::vector<CompletionCandidate> matches =
                registry_.complete_candidates(draft.substr(1));
            if (matches.empty()) {
                return false;
            }
            state.input.draft  = "/" + matches.front().spelling + " ";
            state.input.cursor = state.input.draft.size();
            state.input.clear_paste_chips();
            state.command_hint_selected = 0;
            return true;
        }
        const std::size_t count = state.command_hints.size();
        const std::size_t index = std::min(state.command_hint_selected, count - 1);
        state.input.draft  = "/" + state.command_hints[index].insert + " ";
        state.input.cursor = state.input.draft.size();
        state.input.clear_paste_chips();
        state.command_hints.clear();
        state.command_hint_selected = 0;
        return true;
    }

    // 45-D2.5/46-D5.3: the second pinned `CommandHint` construction site.
    void set_command_hints(SessionUiState& state, const std::vector<std::string>& names) {
        state.command_hints.clear();
        for (const std::string& name : names) {
            for (const CompletionCandidate& candidate : registry_.complete_candidates(name)) {
                if (candidate.spelling != name) {
                    continue;
                }
                state.command_hints.push_back(CommandHint{candidate.command->name,
                                                          command_display_name(*candidate.command),
                                                          candidate.spelling,
                                                          candidate.command->description});
                break;
            }
        }
    }

    // 46-D6: exact -> Dispatch; partial-with-candidates -> Complete; else Submit.
    enum class EnterAction : std::uint8_t { Dispatch, Complete, Submit };

    // 46-D6.1: an exact name/alias dispatches on the first Enter; a partial
    // command-shaped draft with candidates is completed in place and never
    // dispatched. `state` is part of the pinned signature; the classification is
    // independent of it.
    [[nodiscard]] EnterAction classify_enter(const SessionUiState& state,
                                             const std::string& draft) const {
        (void)state;
        if (draft.empty() || draft.front() != '/') {
            return EnterAction::Submit;
        }
        const std::string body  = draft.substr(1);
        const std::size_t split = body.find_first_of(" \t");
        const std::string token = split == std::string::npos ? body : body.substr(0, split);
        if (!token.empty() && registry_.find(token) != nullptr) {
            return EnterAction::Dispatch;
        }
        if (split == std::string::npos && !token.empty() &&
            !registry_.complete_candidates(token).empty()) {
            return EnterAction::Complete;
        }
        // A command-shaped draft that is not a partial completion (a bare `/` or
        // an unknown command) keeps today's `dispatch_command` notice path.
        return EnterAction::Dispatch;
    }

    void scroll_by(bool up, bool page) {
        SessionUiState* state = viewed();
        if (state == nullptr) {
            return;
        }
        if (up && page) {
            state->scroll.pageUp();
        } else if (up) {
            state->scroll.lineUp();
        } else if (page) {
            state->scroll.pageDown();
        } else {
            state->scroll.lineDown();
        }
        model_.dirty.mark(state->id, UiDirtyFlag::Conversation);
    }

    void scroll_to_top() {
        SessionUiState* state = viewed();
        if (state == nullptr) {
            return;
        }
        state->scroll.toTop();
        model_.dirty.mark(state->id, UiDirtyFlag::Conversation);
    }

    void scroll_to_bottom() {
        SessionUiState* state = viewed();
        if (state == nullptr) {
            return;
        }
        state->scroll.toBottom();
        model_.dirty.mark(state->id, UiDirtyFlag::Conversation);
    }

    // Copies text through OSC 52 on the active terminal. The `last_selection_`
    // cache stays useful even when no screen is attached (harness/tests).
    bool copy_to_clipboard(std::string_view text) {
        if (text.empty()) {
            return false;
        }
        bool copied = false;
        if (terminal_ == nullptr) {
            return false;
        }
        copied = terminal_->copyToClipboard(text);
        if (copy_to_system_clipboard(text)) {
            copied = true;
        }
        return copied;
    }

    std::string selection_text(int start_x, int start_y, int end_x, int end_y) {
        if (!last_rendered_ui_ || last_rendered_size_.width <= 0 ||
            last_rendered_size_.height <= 0) {
            return {};
        }
        ftxui::Selection selection(start_x, start_y, end_x, end_y);
        ftxui::Screen    screen(last_rendered_size_.width, last_rendered_size_.height);
        ftxui::Render(screen, last_rendered_ui_.get(), selection);
        return selection.GetParts();
    }

    void handle_mouse_selection(ftxui::Event& event) {
        if (!event.is_mouse()) {
            return;
        }
        const ftxui::Mouse mouse = event.mouse();
        if (mouse.button != ftxui::Mouse::Left) {
            return;
        }
        if (mouse.motion == ftxui::Mouse::Pressed) {
            mouse_selection_active_ = true;
            mouse_selection_start_x_ = mouse.x;
            mouse_selection_start_y_ = mouse.y;
            mouse_selection_end_x_   = mouse.x;
            mouse_selection_end_y_   = mouse.y;
            return;
        }
        if (!mouse_selection_active_) {
            return;
        }
        if (mouse.motion == ftxui::Mouse::Moved) {
            mouse_selection_end_x_ = mouse.x;
            mouse_selection_end_y_ = mouse.y;
            return;
        }
        if (mouse.motion == ftxui::Mouse::Released) {
            mouse_selection_active_ = false;
            mouse_selection_end_x_  = mouse.x;
            mouse_selection_end_y_  = mouse.y;
            if (mouse_selection_start_x_ == mouse_selection_end_x_ &&
                mouse_selection_start_y_ == mouse_selection_end_y_) {
                return;
            }
            std::string text = selection_text(
                mouse_selection_start_x_, mouse_selection_start_y_,
                mouse_selection_end_x_, mouse_selection_end_y_);
            if (text.empty()) {
                return;
            }
            last_selection_text_ = text;
            (void)copy_to_clipboard(text);
        }
    }

    bool handle_wheel_event(ftxui::Event& event) {
        if (!event.is_mouse()) {
            return false;
        }
        const ftxui::Mouse mouse = event.mouse();
        if (mouse.button != ftxui::Mouse::WheelUp &&
            mouse.button != ftxui::Mouse::WheelDown) {
            return false;
        }
        const ftxui::Event arrow = mouse.button == ftxui::Mouse::WheelUp
                                       ? ftxui::Event::ArrowUp
                                       : ftxui::Event::ArrowDown;
        if (model_.exitConfirm.open || model_.dialog.open) {
            return true;
        }
        if (model_.mode == UiMode::Context && model_.context.open) {
            const int delta = mouse.button == ftxui::Mouse::WheelUp
                                  ? -kWheelScrollLines
                                  : kWheelScrollLines;
            model_.context.scroll = std::max(0, model_.context.scroll + delta);
            model_.dirty.markAggregate();
            return true;
        }
        if (model_.mode == UiMode::Switcher) {
            return handle_switcher(arrow);
        }
        if (model_.mode == UiMode::ModelPicker && model_.model_picker.visible) {
            return handle_model_picker(arrow);
        }
        if (model_.mode == UiMode::Rewind) {
            return handle_rewind(arrow);
        }
        if (model_.mode == UiMode::RewindAction) {
            return handle_rewind_action(arrow);
        }
        if (model_.mode == UiMode::Dashboard) {
            return handle_dashboard(arrow);
        }
        const bool up = mouse.button == ftxui::Mouse::WheelUp;
        for (int line = 0; line < kWheelScrollLines; ++line) {
            scroll_by(up, false);
        }
        return true;
    }

    void toggle_folds() {
        SessionUiState* state = viewed();
        if (state == nullptr) {
            return;
        }
        state->expand_all_folds = !state->expand_all_folds;
        model_.dirty.mark(state->id, UiDirtyFlag::Tools | UiDirtyFlag::Conversation);
    }

    bool handle_dialog(const ftxui::Event& event) {
        if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlC) {
            resolve_dialog(payload::PermissionDecisionKind::Deny, GrantScope::Once);
            return true;
        }
        const bool offer_add_root =
            !model_.dialog.force_ask && model_.dialog.add_root.has_value();
        const int option_count = model_.dialog.force_ask ? 2 : (offer_add_root ? 5 : 4);
        if (event == ftxui::Event::ArrowUp) {
            model_.dialog.selected =
                (model_.dialog.selected + option_count - 1) % option_count;
            return true;
        }
        if (event == ftxui::Event::ArrowDown) {
            model_.dialog.selected = (model_.dialog.selected + 1) % option_count;
            return true;
        }
        if (event == ftxui::Event::Return) {
            if (model_.dialog.force_ask) {
                if (model_.dialog.selected == 0) {
                    resolve_dialog(payload::PermissionDecisionKind::Allow, GrantScope::Once);
                } else {
                    resolve_dialog(payload::PermissionDecisionKind::Deny, GrantScope::Once);
                }
                return true;
            }
            switch (model_.dialog.selected) {
                case 0:
                    resolve_dialog(payload::PermissionDecisionKind::Allow, GrantScope::Once);
                    break;
                case 1:
                    resolve_dialog(payload::PermissionDecisionKind::Allow, GrantScope::Session);
                    break;
                case 2:
                    resolve_dialog(payload::PermissionDecisionKind::AllowAlways, GrantScope::Always);
                    break;
                case 3:
                    if (offer_add_root) {
                        resolve_dialog(payload::PermissionDecisionKind::Allow,
                                       GrantScope::Directory);
                    } else {
                        resolve_dialog(payload::PermissionDecisionKind::Deny, GrantScope::Once);
                    }
                    break;
                default:
                    resolve_dialog(payload::PermissionDecisionKind::Deny, GrantScope::Once);
                    break;
            }
            return true;
        }
        if (event.is_character()) {
            const std::string value = event.character();
            if (value.size() == 1) {
                switch (value[0]) {
                    case 'O':
                    case 'o':
                        resolve_dialog(payload::PermissionDecisionKind::Allow,
                                       GrantScope::Once);
                        return true;
                    case 'D':
                    case 'd':
                        resolve_dialog(payload::PermissionDecisionKind::Deny,
                                       GrantScope::Once);
                        return true;
                    case 'A':
                    case 'a':
                        if (!model_.dialog.force_ask) {
                            resolve_dialog(payload::PermissionDecisionKind::AllowAlways,
                                           GrantScope::Always);
                        }
                        return true;
                    case 'S':
                    case 's':
                        if (!model_.dialog.force_ask) {
                            resolve_dialog(payload::PermissionDecisionKind::Allow,
                                           GrantScope::Session);
                        }
                        return true;
                    case 'R':
                    case 'r':
                        if (!model_.dialog.force_ask &&
                            model_.dialog.add_root.has_value()) {
                            resolve_dialog(payload::PermissionDecisionKind::Allow,
                                           GrantScope::Directory);
                        }
                        return true;
                    default:
                        return true;
                }
            }
        }
        // RB-12 is narrowed for exactly A/a, O/o, S/s, R/r, D/d (94-D5/D6);
        // every other printable key is still swallowed. R/r is accepted only
        // when the dialog offers the add-directory option.
        return true;
    }

    void resolve_dialog(payload::PermissionDecisionKind decision, GrantScope scope) {
        const PermissionDialogModel dialog = model_.dialog;
        last_dialog_resolution_ = std::make_pair(decision, scope);
        if (dialog.tool == "exit_plan_mode" &&
            decision != payload::PermissionDecisionKind::Deny) {
            model_.pushNotice("plan exit queued");
            model_.dirty.markAggregate();
        }
        resolvePermission(dialog.session, dialog.request, decision, scope);
    }

    std::string workspace_label(const WorkspaceId& id) const {
        const auto modeled = model_.workspaces.find(id);
        if (modeled != model_.workspaces.end() && !modeled->second.title.empty()) {
            return modeled->second.title;
        }
        for (const WorkspaceHistory& history : model_.catalog.workspaces) {
            if (history.id == id) {
                return history.title.empty() ? history.canonicalPath : history.title;
            }
        }
        return id.value;
    }

    // 22 §4.3/§5.2 (S3): the History Enter path. Selecting a stored session
    // routes through `resume_from_history` (spawn-and-resume when the workspace
    // is not running). Selecting a workspace node only focuses an attached one;
    // an unmodeled workspace is reported through the notice ring (H1).
    void select_history(const SwitcherCursor& cursor) {
        if (cursor.session.has_value()) {
            for (const WorkspaceNode& node : model_.switcher.workspaces) {
                if (node.id != cursor.workspace) {
                    continue;
                }
                for (const SessionNode& session : node.sessions) {
                    if (session.id == *cursor.session && session.kind == "subagent") {
                        // 58-E20/58-D7: a child is never resumed from `/resume`.
                        push_notice("subagent sessions are viewed from their parent (/subagents)");
                        return;
                    }
                }
                break;
            }
            resume_from_history(cursor.workspace, *cursor.session);
            return;
        }
        const auto connection = connections_.find(cursor.workspace);
        const bool attached = connection != connections_.end() &&
                              connection->second->state() == SupervisorLinkState::Attached;
        if (attached) {
            model_.focusWorkspace(cursor.workspace);
            sync_subagent_subscriptions();
            return;
        }
        push_notice("workspace not running: " + workspace_label(cursor.workspace));
    }

    bool handle_switcher(const ftxui::Event& event) {
        const SwitcherSourcePolicy& policy = switcher_policy(model_.switcher.source);
        // 51-D4.2: Ctrl+D is the switcher-only delete key; 58-E1 disables it for
        // the Subagents source (a consumed no-op).
        if (event == ftxui::Event::CtrlD) {
            if (!policy.ctrl_d_enabled) {
                return true;
            }
            return handle_switcher_delete(event);
        }
        // 51-D4.3: any other key disarms a pending delete (mirrors the Esc arm).
        if (model_.switcher.delete_arm == EscArm::Armed) {
            model_.switcher.disarm_delete();
            model_.dirty.markAggregate();
        }
        const bool can_filter = model_.switcher.source != SwitcherSource::Subagents;
        if (event == ftxui::Event::Escape) {
            if (can_filter && clear_filter_or_false()) {
                return true;
            }
            model_.switcher.close();
            model_.mode = UiMode::Conversation;
            catalog_visible_.store(false);
            return true;
        }
        if (event == ftxui::Event::CtrlC ||
            (policy.ctrl_t_closes && event == ftxui::Event::CtrlT)) {
            model_.switcher.close();
            model_.mode = UiMode::Conversation;
            catalog_visible_.store(false);
            return true;
        }
        const bool filtering = model_.switcher.filter.has_value();
        if (event == ftxui::Event::ArrowDown ||
            (!filtering && event.is_character() && event.character() == "j")) {
            model_.switcher.moveDown();
            return true;
        }
        if (event == ftxui::Event::ArrowUp ||
            (!filtering && event.is_character() && event.character() == "k")) {
            model_.switcher.moveUp();
            return true;
        }
        if (event == ftxui::Event::Tab) {
            if (!policy.tab_expands) {
                return true;
            }
            model_.switcher.toggleExpand();
            return true;
        }
        if (event == ftxui::Event::Backspace) {
            if (can_filter) {
                backspace_filter();
            }
            return true;
        }
        if (event == ftxui::Event::CtrlR) {
            if (policy.r_refreshes && catalog_ != nullptr) {
                catalog_->refreshNow();
            }
            return true;
        }
        if (event.is_character()) {
            if (can_filter) {
                append_filter_character(event.character());
            }
            return true;
        }
        if (event == ftxui::Event::Return) {
            const SwitcherCursor cursor = model_.switcher.cursor;
            switch (policy.enter) {
                case SwitcherEnter::Resume:
                    select_history(cursor);
                    break;
                case SwitcherEnter::EnterChild:
                    // 58-I8: the empty leaf is a consumed no-op; the picker stays
                    // open.
                    if (cursor.session.has_value()) {
                        enter_subagent(*cursor.session);
                        model_.switcher.close();
                        model_.mode = UiMode::Conversation;
                        catalog_visible_.store(false);
                    }
                    return true;
                case SwitcherEnter::Focus:
                    if (cursor.session.has_value()) {
                        model_.focusSessionIn(cursor.workspace, *cursor.session);
                    } else {
                        model_.focusWorkspace(cursor.workspace);
                    }
                    sync_subagent_subscriptions();
                    break;
            }
            model_.switcher.close();
            model_.mode = UiMode::Conversation;
            catalog_visible_.store(false);
            return true;
        }
        return true;
    }

    // 51-D4.2/D4.3: the switcher's Ctrl+D arm/confirm handler. The first press
    // arms (capturing the exact target and, for a workspace, its junction-row
    // count); a second press within `kEscArmTimeout` and with the live cursor
    // still equal to the armed target confirms. Any other key or the timeout
    // disarms; a single press never deletes.
    bool handle_switcher_delete(const ftxui::Event& event) {
        (void)event;
        SwitcherOverlayModel& switcher = model_.switcher;
        if (!switcher.cursor.session.has_value()) {
            // There is no registry row to delete any more. Project history is
            // removed explicitly from the filesystem.
            push_notice("project history is removed with rm -rf ~/.ymh/projects/<id>");
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        const bool expired = switcher.delete_armed_at.has_value() &&
                             now - *switcher.delete_armed_at >= kEscArmTimeout;
        if (switcher.delete_arm == EscArm::Armed && !expired &&
            switcher.delete_target.has_value() && *switcher.delete_target == switcher.cursor) {
            const SwitcherCursor target = *switcher.delete_target;
            switcher.disarm_delete();
            if (target.session.has_value()) {
                delete_highlighted_session(target);
            } else {
                delete_highlighted_workspace(target);
            }
            model_.dirty.markAggregate();
            return true;
        }
        if (switcher.cursor.workspace.value.empty()) {
            return true;
        }
        switcher.delete_arm = EscArm::Armed;
        switcher.delete_armed_at = now;
        switcher.delete_target = switcher.cursor;
        switcher.delete_target_session_count = arm_workspace_delete(switcher.cursor);
        model_.dirty.markAggregate();
        return true;
    }

    // 51-D4.5: reads the workspace target's `workspace_sessions` junction set
    // once, at arm time. Its size is the confirmation count (not the Live model's
    // session list, 51-L3) and the set is the cascade's removal list; a junction
    // that reappears before the confirm makes `removeWorkspace` refuse (51-F20).
    std::size_t arm_workspace_delete(const SwitcherCursor& cursor) {
        pending_workspace_delete_junctions_.clear();
        if (cursor.session.has_value() || options_.registry == nullptr) {
            return 0;
        }
        try {
            pending_workspace_delete_junctions_ = options_.registry->listSessions(cursor.workspace);
        } catch (const std::exception&) {
            pending_workspace_delete_junctions_.clear();
        }
        return pending_workspace_delete_junctions_.size();
    }

    [[nodiscard]] bool workspace_has_live_daemon(const WorkspaceId& workspace) const {
        const auto it = model_.workspaces.find(workspace);
        return it != model_.workspaces.end() && live_switcher_renderable(it->second);
    }

    // 51-D4.4/51-I22: a session delete goes through the owning daemon's
    // `session.delete` RPC (only_if_empty=false, force=false). The daemon performs
    // both layers and enforces its own refusals; the supervisor never writes the
    // store. A workspace with no live daemon is refused (51-F22).
    void delete_highlighted_session(const SwitcherCursor& cursor) {
        if (!cursor.session.has_value()) {
            return;
        }
        const SessionId   session   = *cursor.session;
        const WorkspaceId workspace = cursor.workspace;
        const std::optional<SwitcherCursor> next = next_cursor_after_session_delete(cursor);
        if (!workspace_has_live_daemon(workspace)) {
            // Ctrl+D can stop a daemon; deleting a stored session must still
            // work afterwards. With no writer resident, open the host-scoped
            // store directly and append the terminal event (the same operation
            // `SessionManager::deleteSession` performs in the daemon).
            delete_session_without_daemon(workspace, session, next);
            return;
        }
        nlohmann::json params{{"session", session.value},
                              {"confirm", true},
                              {"only_if_empty", false},
                              {"force", false}};
        submit_to(workspace, std::string(protocol::method::kSessionDelete), std::move(params),
                  [this, workspace, session, next](SupervisorReply reply) {
                      if (!reply.ok) {
                          const std::string text = session_delete_refusal(reply);
                          enqueue([this, text] { push_notice(text); });
                          return;
                      }
                      enqueue([this, workspace, session, next] {
                          apply_session_deleted(workspace, session, next);
                      });
                  });
    }

    void delete_session_without_daemon(const WorkspaceId& workspace, const SessionId& session,
                                       const std::optional<SwitcherCursor>& next) {
        if (options_.registry == nullptr) {
            push_notice("cannot delete session: registry unavailable");
            return;
        }
        const std::optional<WorkspaceRecord> record = options_.registry->findById(workspace);
        if (!record.has_value()) {
            push_notice("cannot delete session: project is no longer registered");
            return;
        }

        const SessionStorePaths paths = locate_session_store(record->canonicalPath);
        PersistenceConfig       config;
        config.workspace_root  = record->canonicalPath;
        config.db_path         = paths.db_path;
        config.lock_path       = paths.lock_path;
        config.store_lock_path = paths.store_lock_path;
        config.boot_id         = BootId{"tui-delete"};

        std::unique_ptr<SessionPersistence> store;
        try {
            store = SessionPersistence::open(config);
        } catch (const StoreOpenError& error) {
            if (error.code() == StoreOpenErrorCode::Locked) {
                push_notice("workspace started; try again");
            } else {
                push_notice("cannot delete session: " + std::string{error.what()});
            }
            return;
        } catch (const std::exception& error) {
            push_notice("cannot delete session: " + std::string{error.what()});
            return;
        }

        try {
            TypedEvent<payload::SessionEnded> ended;
            ended.id         = make_event_id();
            ended.session_id = session;
            ended.timestamp  = std::chrono::system_clock::now();
            ended.payload    = payload::SessionEnded{payload::SessionEndReason::Deleted};
            store->eraseWithEvent(session, encode(ended));
        } catch (const DependentSessionError&) {
            push_notice("session has dependent sessions");
            return;
        } catch (const std::exception& error) {
            push_notice("session delete failed: " + std::string{error.what()});
            return;
        }

        // Release the sidecar lock before the catalog refresh; the daemon may
        // be respawned right after the row disappears.
        store.reset();
        apply_session_deleted(workspace, session, next);
    }

    // 51-D4.10: the cursor after deleting `cursor`'s session — the previous
    // session in the same workspace, or the workspace node when none remain.
    std::optional<SwitcherCursor> next_cursor_after_session_delete(
        const SwitcherCursor& cursor) const {
        for (const WorkspaceNode& node : model_.switcher.workspaces) {
            if (node.id != cursor.workspace) {
                continue;
            }
            for (std::size_t index = 0; index < node.sessions.size(); ++index) {
                if (!cursor.session.has_value() || node.sessions[index].id != *cursor.session) {
                    continue;
                }
                SwitcherCursor next;
                next.workspace = cursor.workspace;
                if (index > 0) {
                    next.session = node.sessions[index - 1].id;
                }
                return next;
            }
            break;
        }
        return std::nullopt;
    }

    void apply_session_deleted(const WorkspaceId& workspace, const SessionId& session,
                               const std::optional<SwitcherCursor>& next) {
        model_.eraseSession(workspace, session);
        daemon_turn_status_.erase(session);
        // 58-E43: an external `session.delete` for a viewed child pops the path.
        reconcile_subagent_path();
        if (next.has_value()) {
            model_.switcher.cursor = *next;
        }
        for (WorkspaceNode& node : model_.switcher.workspaces) {
            if (node.id != workspace) {
                continue;
            }
            std::erase_if(node.sessions,
                          [&session](const SessionNode& entry) { return entry.id == session; });
            break;
        }
        refresh_after_delete();
    }

    // 51-D4.5/D4.6/51-I23: a workspace delete is a registry-only cascade,
    // reachable only for a non-running workspace from the History source. It
    // states the junction count, removes each junction, then the workspace row.
    // A Live-source delete and a workspace with a live daemon are always refused.
    void delete_highlighted_workspace(const SwitcherCursor& cursor) {
        const WorkspaceId workspace = cursor.workspace;
        if (model_.switcher.source == SwitcherSource::Live || workspace_has_live_daemon(workspace)) {
            push_notice("stop the workspace first");
            return;
        }
        if (options_.registry == nullptr) {
            push_notice("cannot delete workspace: registry unavailable");
            return;
        }
        // 51-D4.5: re-check the live claim before each mutation so a daemon that
        // starts mid-cascade stops the delete (already-removed junctions are
        // durable and not rolled back, OQ-51-9).
        for (const WorkspaceSessionRecord& row : pending_workspace_delete_junctions_) {
            if (workspace_has_live_daemon(workspace)) {
                push_notice("stop the workspace first");
                return;
            }
            try {
                options_.registry->removeSession(workspace, row.sessionId);
            } catch (const RegistryError& error) {
                push_notice(registry_refusal_text(error.code()));
                return;
            } catch (const std::exception& error) {
                push_notice(std::string("workspace delete failed: ") + error.what());
                return;
            }
        }
        try {
            options_.registry->removeWorkspace(workspace);
        } catch (const RegistryError& error) {
            push_notice(registry_refusal_text(error.code()));
            return;
        } catch (const std::exception& error) {
            push_notice(std::string("workspace delete failed: ") + error.what());
            return;
        }
        apply_workspace_deleted(workspace);
    }

    void apply_workspace_deleted(const WorkspaceId& workspace) {
        model_.eraseWorkspace(workspace);
        // 58-E44: defensive; unreachable with a viewed child (its workspace is
        // live, so `delete_highlighted_workspace` refuses it).
        reconcile_subagent_path();
        std::erase_if(model_.switcher.workspaces,
                      [&workspace](const WorkspaceNode& node) { return node.id == workspace; });
        if (model_.switcher.workspaces.empty()) {
            model_.switcher.close();
            model_.mode = UiMode::Conversation;
            catalog_visible_.store(false);
            model_.dirty.markAggregate();
            return;
        }
        if (model_.switcher.cursor.workspace == workspace) {
            model_.switcher.clamp_cursor();
        }
        refresh_after_delete();
    }

    // 51-D4.10 (51-M4/51-I27): after a successful delete, re-clamp the cursor to
    // a valid node and re-read the list from its source.
    void refresh_after_delete() {
        model_.switcher.clamp_cursor();
        if (model_.switcher.source == SwitcherSource::History) {
            if (catalog_ != nullptr) {
                catalog_->refreshNow();
            }
        } else {
            resnapshot_switcher();
            refresh_sessions(model_.switcher.cursor.workspace);
        }
        model_.dirty.markAggregate();
    }

    static std::string session_delete_refusal(const SupervisorReply& reply) {
        switch (reply.error_code) {
            case static_cast<int>(protocol::AppCode::DependentSession):
                return "session has dependent sessions";
            case static_cast<int>(protocol::AppCode::UnknownSession):
                return "session is already gone";
            case static_cast<int>(protocol::RpcCode::InvalidParams):
                return reply.error.empty() ? std::string("session delete refused")
                                           : "session delete refused: " + reply.error;
            default:
                return reply.error.empty() ? std::string("session delete failed")
                                           : "session delete failed: " + reply.error;
        }
    }

    static std::string registry_refusal_text(RegistryErrorCode code) {
        switch (code) {
            case RegistryErrorCode::WorkspaceNotEmpty:
                return "workspace is not empty";
            case RegistryErrorCode::HostClaimed:
                return "stop the workspace first";
            case RegistryErrorCode::MutationInProgress:
                return "another registry mutation is in progress";
            case RegistryErrorCode::UnknownWorkspace:
                return "workspace is already gone";
            default:
                return "workspace delete failed";
        }
    }

    bool handle_input(const ftxui::Event& event) {
        if (model_.activeWorkspace() == nullptr && model_.stoppedWorkspace.has_value()) {
            if (event == ftxui::Event::Return) {
                restart_stopped_workspace();
                return true;
            }
            // Swallow composer edits until the user explicitly restarts the
            // workspace; never spill the draft into another project.
            return true;
        }
        SessionUiState* state = active();
        if (state == nullptr) {
            if (model_.workspaces.empty()) {
                // 49-D1: the empty screen is typeable; the draft lives in the
                // zero-workspace composer until the first prompt creates one.
                state = &model_.pendingComposer;
            } else {
                state = model_.ensureActiveSession();
            }
        }
        if (state == nullptr) {
            WorkspaceModel* workspace = model_.activeWorkspace();
            if (workspace != nullptr && workspace->activeSessionId().value.empty()) {
                create_session(workspace->id, std::string{});
            }
            return false;
        }
        // 58-E8/58-I4: while a child is viewed the composer is read-only as a
        // dispatch guard — Esc pops one level, every other key is consumed (no
        // submit, no completion, no draft mutation, no `agent.*` RPC).
        if (!model_.subagent_path.empty()) {
            if (event == ftxui::Event::Escape) {
                return_subagent();
            }
            return true;
        }
        // 81-D3/81-I4: ArrowLeft on an empty composer opens the dashboard. A
        // non-empty draft falls through to `cursor_left` below.
        if (event == ftxui::Event::ArrowLeft && state->input.draft.empty()) {
            open_dashboard();
            return true;
        }
        InputModel& input = state->input;
        if (event.is_character() && modal_tail_suppression_active()) {
            return true;
        }
        // 62-D2 (Rev 2): a composer edit arms the caret-visibility grace window,
        // so the caret stays visible while the focused turn animates.
        if (event.is_character() || event == ftxui::Event::Backspace ||
            event == ftxui::Event::Delete || event == ftxui::Event::ArrowLeft ||
            event == ftxui::Event::ArrowRight || event == ftxui::Event::ArrowLeftCtrl ||
            event == ftxui::Event::ArrowRightCtrl || event == ftxui::Event::ArrowUp ||
            event == ftxui::Event::ArrowDown || event == ftxui::Event::CtrlU ||
            event == ftxui::Event::CtrlW) {
            state->composer_input_at = std::chrono::steady_clock::now();
        }
        // 48-D2.4: any other handled key disarms a pending interrupt.
        if (event != ftxui::Event::Escape && state->esc_arm == EscArm::Armed) {
            state->esc_arm = EscArm::Disarmed;
            state->esc_arm_opens_rewind = false;
            state->esc_armed_at.reset();
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
        }
        // 45-D5.1 / 48-D2.6: Esc hides a visible completion list without
        // touching the draft. With no list, Esc arms the interrupt and a second
        // Esc cancels the active turn. When idle with an empty composer, the
        // second Esc opens the rewind picker (Claude Code parity).
        if (event == ftxui::Event::Escape) {
            if (!state->command_hints.empty() || !state->mention_hints.empty()) {
                state->hints_dismissed     = true;
                state->mentions_dismissed  = true;
                state->command_hints.clear();
                state->mention_hints.clear();
                state->command_hint_selected = 0;
                state->mention_hint_selected = 0;
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            if (state->esc_arm == EscArm::Armed) {
                const bool rewind = state->esc_arm_opens_rewind;
                state->esc_arm = EscArm::Disarmed;
                state->esc_arm_opens_rewind = false;
                state->esc_armed_at.reset();
                if (rewind && !model_.has_active_turn() && state->input.draft.empty()) {
                    open_rewind(std::string{});
                } else if (model_.has_active_turn()) {
                    cancelActive();
                }
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            if (model_.has_active_turn()) {
                state->esc_arm = EscArm::Armed;
                state->esc_arm_opens_rewind = false;
                state->esc_armed_at = std::chrono::steady_clock::now();
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            } else if (state->input.draft.empty()) {
                state->esc_arm = EscArm::Armed;
                state->esc_arm_opens_rewind = true;
                state->esc_armed_at = std::chrono::steady_clock::now();
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            }
            return true;
        }
        if (event == ftxui::Event::Return) {
            // Claude Code parity: Enter accepts an open @path suggestion; the
            // next Enter submits the completed prompt.
            if (mention_list_active(*state) && complete_selected_mention(*state)) {
                return true;
            }
            // 86-D6: the sole producer of the model-bound string; chips expand
            // to their out-of-band text so no placeholder reaches the model.
            const std::string text = input.expand_paste_chips();
            switch (classify_enter(*state, text)) {
                case EnterAction::Complete:
                    // 46-D6.3: completion is non-destructive; a second Enter
                    // dispatches the now-exact draft.
                    complete_selected_command(*state);
                    refresh_hints(*state);
                    model_.dirty.mark(state->id, UiDirtyFlag::Input);
                    return true;
                case EnterAction::Dispatch:
                    if (dispatch_command(text)) {
                        model_.appendPromptHistory(state->id, text);
                        input.draft.clear();
                        input.cursor = 0;
                        input.saved_draft.clear();
                        input.clear_paste_chips();
                        state->command_hints.clear();
                        state->mention_hints.clear();
                        state->command_hint_selected = 0;
                        state->mention_hint_selected = 0;
                        model_.dirty.mark(state->id,
                                          UiDirtyFlag::Input | UiDirtyFlag::Conversation);
                        return true;
                    }
                    submit(text);
                    return true;
                case EnterAction::Submit:
                    submit(text);
                    return true;
            }
            return true;
        }
        if (event == ftxui::Event::Tab) {
            if (mention_list_active(*state) && complete_selected_mention(*state)) {
                return true;
            }
            if (command_list_active(*state) || bare_slash_prefix(input.draft)) {
                if (complete_selected_command(*state)) {
                    model_.dirty.mark(state->id, UiDirtyFlag::Input);
                    return true;
                }
                return false;
            }
            if (input.draft.empty()) {
                cycle_agent(1);
                return true;
            }
            return false;
        }
        if (event == ftxui::Event::TabReverse) {
            if (command_list_active(*state) || bare_slash_prefix(input.draft)) {
                return false;
            }
            // Claude Code parity: Shift+Tab cycles permission modes.
            cycle_permission_mode();
            return true;
        }
        if (event == ftxui::Event::Backspace) {
            if (input.backspace_atom()) {
                state->hints_dismissed    = false;
                state->mentions_dismissed = false;
                refresh_hints(*state);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            }
            return true;
        }
        if (event == ftxui::Event::Delete) {
            if (input.delete_forward()) {
                state->hints_dismissed    = false;
                state->mentions_dismissed = false;
                refresh_hints(*state);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            }
            return true;
        }
        // 48-D4: Ctrl+Arrow moves by character-class words; the plain arrows
        // (48-D5) move glyph-wise so the cursor never lands inside a UTF-8 glyph.
        if (event == ftxui::Event::ArrowLeftCtrl) {
            input.cursor = input.word_left_boundary(input.cursor);
            refresh_mention_hints(*state);
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
            return true;
        }
        if (event == ftxui::Event::ArrowRightCtrl) {
            input.cursor = input.word_right_boundary(input.cursor);
            refresh_mention_hints(*state);
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
            return true;
        }
        if (event == ftxui::Event::ArrowLeft) {
            input.cursor = input.cursor_left(input.cursor);
            refresh_mention_hints(*state);
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
            return true;
        }
        if (event == ftxui::Event::ArrowRight) {
            input.cursor = input.cursor_right(input.cursor);
            refresh_mention_hints(*state);
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
            return true;
        }
        if (event == ftxui::Event::ArrowUp) {
            // Mention completion precedes slash completion and history recall.
            if (mention_list_active(*state)) {
                move_mention_selection(*state, -1);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            // 45-D1.2: the command list takes precedence over history recall.
            if (command_list_active(*state)) {
                move_hint_selection(*state, -1);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            // 59-D7: a later visual row claims the arrow; the first row falls
            // through to history.
            const int text_width = std::max(1, composer_terminal_width_ - kComposerTextInset);
            if (composer_move_cursor_vertical(input.draft, input.cursor, -1, text_width,
                                              input.chip_spans())) {
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            if (input.history_up()) {
                refresh_hints(*state);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            }
            return true;
        }
        if (event == ftxui::Event::ArrowDown) {
            if (mention_list_active(*state)) {
                move_mention_selection(*state, 1);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            if (command_list_active(*state)) {
                move_hint_selection(*state, 1);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            // 59-D7: the last visual row falls through to history.
            const int text_width = std::max(1, composer_terminal_width_ - kComposerTextInset);
            if (composer_move_cursor_vertical(input.draft, input.cursor, 1, text_width,
                                              input.chip_spans())) {
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
                return true;
            }
            if (input.history_down()) {
                refresh_hints(*state);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            }
            return true;
        }
        if (event == ftxui::Event::CtrlU) {
            input.clear_line();
            state->hints_dismissed = false;
            refresh_hints(*state);
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
            return true;
        }
        if (event == ftxui::Event::CtrlW) {
            if (input.delete_word()) {
                state->hints_dismissed    = false;
                state->mentions_dismissed = false;
                refresh_hints(*state);
                model_.dirty.mark(state->id, UiDirtyFlag::Input);
            }
            return true;
        }
        if (event == ftxui::Event::CtrlE) {
            edit_prompt(*state);
            return true;
        }
        if (event.is_character()) {
            input.draft.insert(input.cursor, event.character());
            input.cursor += event.character().size();
            state->hints_dismissed    = false;
            state->mentions_dismissed = false;
            refresh_hints(*state);
            model_.dirty.mark(state->id, UiDirtyFlag::Input);
            return true;
        }
        return false;
    }

    void refresh_status_context(const WorkspaceId& workspace, const SessionId& session) {
        // The status line's permission mode is daemon state; refresh it whenever
        // the session is (re)opened instead of assuming the deployment baseline.
        if (SessionUiState* state = model_.session(session);
            state != nullptr && state->status.sandbox_mode.empty()) {
            state->status.sandbox_mode = default_sandbox_mode();
            model_.dirty.mark(session, UiDirtyFlag::Status);
        }
        submit_to(workspace, std::string(protocol::method::kSandboxGet),
                  nlohmann::json{{"session", session.value}},
                  [this, session](SupervisorReply reply) {
                      if (!reply.ok || !reply.result.is_object()) {
                          return;
                      }
                      std::string mode   = reply.result.value("mode", std::string{});
                      std::string policy = reply.result.value("policy", std::string{});
                      enqueue([this, session, mode = std::move(mode),
                               policy = std::move(policy)]() mutable {
                          SessionUiState* state = model_.session(session);
                          if (state == nullptr) {
                              return;
                          }
                          if (!mode.empty()) {
                              state->status.sandbox_mode = std::move(mode);
                          }
                          if (!policy.empty()) {
                              state->status.approval_policy = std::move(policy);
                          }
                          model_.dirty.mark(session, UiDirtyFlag::Status);
                      });
                  });
        submit_to(workspace, std::string(protocol::method::kContextShow),
                  nlohmann::json{{"session", session.value}},
                  [this, session](SupervisorReply reply) {
                      ContextSnapshot snapshot;
                      const bool loaded = reply.ok && parse_context_snapshot(reply.result, snapshot);
                      enqueue([this, session, loaded, snapshot]() mutable {
                          SessionUiState* state = model_.session(session);
                          if (state == nullptr) {
                              return;
                          }
                          if (!loaded) {
                              state->status.context_used_tokens =
                                  static_cast<std::uint64_t>(std::max<std::int64_t>(
                                      0, state->status.input_tokens));
                              model_.dirty.mark(session, UiDirtyFlag::Status);
                              return;
                          }
                          state->status.context_used_tokens = snapshot.used_tokens;
                          state->status.context_window_tokens =
                              snapshot.budget.window_tokens != 0
                                  ? snapshot.budget.window_tokens
                                  : static_cast<std::uint64_t>(
                                        options_.config.agent.compaction.context_window_tokens);
                          model_.dirty.mark(session, UiDirtyFlag::Status);
                      });
                  });
    }

    // 18 §4.3 (M9): opens the read-only context overlay. Every request bumps the
    // generation, superseding any in-flight one; the reply is applied only while
    // its generation still matches (checked on the pump thread and again on the
    // UI thread), so a late reply can never re-open a dismissed overlay.
    void open_context() {
        WorkspaceModel* workspace = model_.activeWorkspace();
        SessionUiState* state = active();
        if (workspace == nullptr || state == nullptr) {
            return;
        }
        disarm_esc();
        const SessionId     session = state->id;
        const std::uint64_t generation = bump_context_generation(context_generation_);
        submit_to(workspace->id, std::string(protocol::method::kContextShow),
                  nlohmann::json{{"session", session.value}},
                  [this, session, generation](SupervisorReply reply) {
                      if (!context_reply_is_current(context_generation_, generation)) {
                          return;
                      }
                      ContextOverlayModel overlay;
                      overlay.session = session;
                      if (reply.ok) {
                          overlay.loaded =
                              parse_context_snapshot(reply.result, overlay.snapshot);
                          if (!overlay.loaded) {
                              overlay.note = "malformed snapshot";
                          } else {
                              overlay.note = overlay.snapshot.note;
                          }
                      } else {
                          overlay.note = reply.error;
                      }
                      enqueue([this, overlay = std::move(overlay), generation]() mutable {
                          if (!context_reply_is_current(context_generation_, generation)) {
                              return;
                          }
                          model_.context = std::move(overlay);
                          model_.context.open = true;
                          model_.mode = UiMode::Context;
                          model_.dirty.markAggregate();
                      });
                  });
    }

    void close_context() {
        (void)bump_context_generation(context_generation_);
        model_.context.open = false;
        model_.mode = UiMode::Conversation;
        model_.dirty.markAggregate();
    }

    bool handle_context(const ftxui::Event& event) {
        if (event == ftxui::Event::Escape || event == ftxui::Event::CtrlC ||
            (event.is_character() && event.character() == "q")) {
            close_context();
            return true;
        }
        if (event.is_character() && event.character() == "r") {
            open_context();
            return true;
        }
        if (event.is_character() && event.character() == "g") {
            model_.context.view = 0;
            model_.context.scroll = 0;
            model_.dirty.markAggregate();
            return true;
        }
        if (event.is_character() && event.character() == "t") {
            model_.context.view = 1;
            model_.context.scroll = 0;
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::Tab) {
            model_.context.view = model_.context.view == 0 ? 1 : 0;
            model_.context.scroll = 0;
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::ArrowDown || event == ftxui::Event::PageDown) {
            const int step = event == ftxui::Event::PageDown ? kContextScrollPage : 1;
            model_.context.scroll += step;
            model_.dirty.markAggregate();
            return true;
        }
        if (event == ftxui::Event::ArrowUp || event == ftxui::Event::PageUp) {
            const int step = event == ftxui::Event::PageUp ? kContextScrollPage : 1;
            model_.context.scroll = std::max(0, model_.context.scroll - step);
            model_.dirty.markAggregate();
            return true;
        }
        return true;
    }

    bool handle_event(ftxui::Event event) {
        const bool handled = handle_event_inner(std::move(event));
        // RB-12/RB-18: reconcile the composer snapshot *after* dispatch, so a
        // modal that closed during this event releases its snapshot and records
        // the true close instant immediately. Anchoring the burst-tail window
        // here (rather than at the first event of a later input batch) keeps a
        // delayed deliberate keystroke from being swallowed.
        sync_modal_composer();
        // 97-D3/97-I12: every input dispatch ends by opening the viewed
        // session's queued prompt if the mode now allows it.
        model_.openPendingPermissionIfAny();
        return handled;
    }

    // 66-D3: bracketed paste. Returns true when the event belongs to a paste
    // (an open marker, buffered content, or the close marker) and must not reach
    // the key handlers. Newlines and tabs inside a paste are literal draft
    // characters, never Return/Tab semantics. `handle_event_inner` calls this
    // before every modal/key branch, so content is captured regardless of mode.
    bool handle_paste_event(const ftxui::Event& event) {
        static const ftxui::Event kPasteOpen =
            ftxui::Event::Special(std::string(kBracketedPasteOpen));
        static const ftxui::Event kPasteClose =
            ftxui::Event::Special(std::string(kBracketedPasteClose));
        // 66-D10: FTXUI posts a single NUL byte as its resize sentinel
        // (`Event::Special({0})`, screen_interactive.cpp:1066). `Event::Custom`
        // is the same event value (event.cpp:327; `operator==` compares `input_`),
        // so the Custom branch below consumes it. The sentinel is named
        // explicitly so the coverage is documented and does not silently depend
        // on that coincidence.
        static const ftxui::Event kResizeSentinel =
            ftxui::Event::Special(std::string(1, '\0'));
        if (event == kPasteOpen) {
            // 66-F3 (LOW-8): a nested open marker is a malformed run; flush what
            // accumulated instead of dropping it, then re-arm.
            if (paste_active_) {
                flush_paste();
            }
            paste_active_         = true;
            paste_buffer_.clear();
            paste_last_event_at_ = options_.monotonic_clock();
            return true;
        }
        if (!paste_active_ && is_paste_key(event)) {
            if (std::optional<std::string> text = read_system_clipboard();
                text.has_value()) {
                insert_pasted_text(std::move(*text));
            } else {
                model_.pushNotice(
                    "paste: use terminal paste (Ctrl+Shift+V / Cmd+V)");
                model_.dirty.markAggregate();
            }
            return true;
        }
        if (!paste_active_) {
            return false;
        }
        // 66-F4: a truncated paste (no close marker) must not swallow later
        // keystrokes. On an idle gap, flush what arrived and dispatch this event
        // normally.
        const auto now = options_.monotonic_clock();
        if (event != kPasteClose && now - paste_last_event_at_ > kPasteIdleFlush) {
            paste_active_ = false;
            flush_paste();
            return false;
        }
        paste_last_event_at_ = now;
        if (event == kPasteClose) {
            paste_active_ = false;
            flush_paste();
            return true;
        }
        if (event == ftxui::Event::Custom || event == kResizeSentinel) {
            drain();
            return true;
        }
        if (event.is_mouse() || event.is_cursor_position() || event.is_cursor_shape()) {
            return true;
        }
        paste_buffer_ += event.input();
        if (paste_buffer_.size() > kMaxPasteBytes) {
            flush_paste();
        }
        return true;
    }

    // 66-D4: one bulk insert of the accumulated paste into the composer draft.
    // Never submits; never runs the per-character refresh/hint cycle. The
    // read-only child view (58-E8) is respected: a paste there is discarded
    // rather than mutating the frozen composer.
    void flush_paste() {
        std::string text = std::move(paste_buffer_);
        paste_buffer_.clear();
        if (text.empty()) {
            return;
        }
        insert_pasted_text(std::move(text));
    }

    void insert_pasted_text(std::string text) {
        if (text.empty() || !model_.subagent_path.empty()) {
            return;
        }
        SessionUiState* state = active();
        if (state == nullptr) {
            state = model_.workspaces.empty() ? &model_.pendingComposer
                                              : model_.ensureActiveSession();
        }
        if (state == nullptr) {
            return;
        }
        InputModel& input = state->input;
        (void)input.insert_paste(text);
        // 66-F3 (M1): a paste made while a modal owns the keyboard must survive
        // `release_modal_composer`, which restores the snapshot taken at open.
        // Mirror the insert into the live snapshot so the text is not dropped.
        // 86-A2: `insert_paste` gives the snapshot its own registry entry.
        if (modal_composer_snapshot_.has_value() &&
            modal_composer_snapshot_->session == state->id) {
            InputModel& snapshot = modal_composer_snapshot_->input;
            (void)snapshot.insert_paste(text);
        }
        state->hints_dismissed   = false;
        state->mentions_dismissed = false;
        state->composer_input_at = std::chrono::steady_clock::now();
        state->esc_arm           = EscArm::Disarmed;
        state->esc_arm_opens_rewind = false;
        state->esc_armed_at.reset();
        refresh_hints(*state);
        // 66-F3 (M1/L5): keep the modal snapshot's hints in step with the draft
        // so a modal close does not restore pre-paste completion hints.
        if (modal_composer_snapshot_.has_value() &&
            modal_composer_snapshot_->session == state->id) {
            modal_composer_snapshot_->command_hints = state->command_hints;
            modal_composer_snapshot_->command_hint_selected =
                state->command_hint_selected;
        }
        model_.dirty.mark(state->id, UiDirtyFlag::Input);
    }

    bool handle_event_inner(ftxui::Event event) {
        if (handle_paste_event(event)) {
            return true;
        }
        if (event == ftxui::Event::Custom) {
            drain();
            return true;
        }
        if (handle_wheel_event(event)) {
            return true;
        }
        if (model_.exitConfirm.open) {
            return handle_exit_confirm(event);
        }
        if (model_.dialog.open) {
            disarm_esc();
            return handle_dialog(event);
        }
        if (model_.mode == UiMode::Context && model_.context.open) {
            return handle_context(event);
        }
        if (model_.mode == UiMode::Switcher) {
            return handle_switcher(event);
        }
        if (model_.mode == UiMode::ModelPicker && model_.model_picker.visible) {
            return handle_model_picker(event);
        }
        // 79-D6: the rewind picker sits above the dashboard and below the
        // ModelPicker; it consumes every key while it owns the screen.
        if (model_.mode == UiMode::Rewind) {
            return handle_rewind(event);
        }
        // 80-D9: the action menu is a peer of the list, above the dashboard.
        if (model_.mode == UiMode::RewindAction) {
            return handle_rewind_action(event);
        }
        // 81-D1/81-I19: the dashboard guard precedes the globals, so every key
        // reaches `handle_dashboard` while it is the top focus owner.
        if (model_.mode == UiMode::Dashboard) {
            return handle_dashboard(event);
        }
        if (event.is_mouse()) {
            handle_mouse_selection(event);
            return false;
        }
        // 58-E6: Ctrl+C is suppressed while a child is viewed (it must never
        // cancel the parent turn).
        if (event == ftxui::Event::CtrlC && !model_.subagent_path.empty()) {
            return true;
        }
        // 58-E7: Ctrl+T opens the Subagents picker at the current view level.
        if (event == ftxui::Event::CtrlT) {
            open_subagents();
            return true;
        }
        if (event == ftxui::Event::CtrlS || event == ftxui::Event::CtrlP) {
            open_dashboard();
            catalog_visible_.store(false);
            if (catalog_ != nullptr) {
                catalog_->refreshNow();
            }
            return true;
        }
        if (event == ftxui::Event::CtrlQ) {
            begin_exit(/*allow_prompt=*/true);
            return true;
        }
        if (event == ftxui::Event::CtrlC) {
            cancelActive();
            return true;
        }
        if (event == ftxui::Event::CtrlN) {
            new_session();
            return true;
        }
        if (event == ftxui::Event::CtrlO) {
            toggle_folds();
            return true;
        }
        if (event == ftxui::Event::PageUp) {
            scroll_by(true, true);
            return true;
        }
        if (event == ftxui::Event::PageDown) {
            scroll_by(false, true);
            return true;
        }
        if (is_ctrl_up(event)) {
            scroll_by(true, false);
            return true;
        }
        if (is_ctrl_down(event)) {
            scroll_by(false, false);
            return true;
        }
        if (is_copy_key(event)) {
            std::string text;
            if (screen_ != nullptr) {
                text = screen_->GetSelection();
            }
            if (text.empty()) {
                text = last_selection_text_;
            }
            if (!text.empty()) {
                last_selection_text_ = text;
                (void)copy_to_clipboard(text);
            }
            return true;
        }
        if (is_ctrl_home(event)) {
            scroll_to_top();
            return true;
        }
        if (is_ctrl_end(event)) {
            scroll_to_bottom();
            return true;
        }
        if (is_shift_up(event)) {
            scroll_by(true, false);
            return true;
        }
        if (is_shift_down(event)) {
            scroll_by(false, false);
            return true;
        }
        if (is_shift_page_up(event)) {
            scroll_to_top();
            return true;
        }
        if (is_shift_page_down(event)) {
            scroll_to_bottom();
            return true;
        }
        return handle_input(event);
    }

    int run_loop() {
        TerminalLayer terminal(STDIN_FILENO);
        terminal.enterRawMode();
        terminal.enterBracketedPaste();
        const BracketedPasteSignalGuard paste_signal_guard(terminal.bracketedPasteActive());
        ftxui::ScreenInteractive screen = ftxui::ScreenInteractive::Fullscreen();
        screen_ = &screen;
        terminal_ = &terminal;
        const bool color = resolve_color(terminal.capabilities(), options_.config.ui.color);
        const Theme theme = make_theme(color, ThemeVariant::Dark);

        auto renderer = ftxui::Renderer([this, &screen, theme] {
            const TerminalSize size{screen.dimx(), screen.dimy()};
            composer_terminal_width_ = size.width;
            auto ui = build_ui(model_, size, theme, &scroll_metrics_);
            last_rendered_ui_   = ui;
            last_rendered_size_ = size;
            if (SessionUiState* target = viewed()) {
                target->scroll.observeGeometry(scroll_metrics_.content_rows,
                                               scroll_metrics_.viewport_rows);
            }
            return ui;
        });
        auto component = ftxui::CatchEvent(
            renderer, [this](ftxui::Event event) { return handle_event(std::move(event)); });

        quit_.store(false);
        animation_active_.store(false);
        last_tick_ = std::chrono::steady_clock::now();
        std::thread timer([this] {
            auto last_presence_post = std::chrono::steady_clock::now();
            while (!quit_.load()) {
                std::this_thread::sleep_for(kFrameInterval);
                if (screen_ == nullptr) {
                    continue;
                }
                // RB-18: only an active animation may force a repaint. Posting
                // Event::Custom invalidates FTXUI's frame and re-emits the whole
                // screen (re-asserting the terminal cursor), so an idle TUI stays
                // silent here and the cursor cannot flicker in an unfocused pane.
                if (animation_active_.load()) {
                    screen_->PostEvent(ftxui::Event::Custom);
                    continue;
                }
                const auto now = std::chrono::steady_clock::now();
                // 77-D3/N1: schedule the opening-expiry callback independently of
                // `animation_active_` (false while a placeholder is pending), so
                // an idle-attached open still ages out. Falls through to the
                // presence heartbeat when nothing expires or the rate limit holds.
                if (maybe_post_opening_expiry(now, [this](std::function<void()> expiry) {
                        screen_->Post(ftxui::Task{ftxui::Closure{std::move(expiry)}});
                    })) {
                    continue;
                }
                if (now - last_presence_post < kPresencePostInterval) {
                    continue;
                }
                last_presence_post = now;
                screen_->Post(ftxui::Task{ftxui::Closure{[this] { tick_presence(); }}});
            }
        });

        // 66-D5/L1 + 66-D12: the teardown is the guard's destructor so it runs on
        // the normal return and on a `screen.Loop` throw. A throwing loop must not
        // reach `timer`'s std::thread destructor with `quit_` still false (the
        // join would hang before `~TerminalLayer` could emit DECRST). Restore
        // DECRST before the (up to 50 ms) timer join, so no SIGINT/SIGTERM window
        // exists between the loop ending and the restore.
        struct RunLoopExitGuard {
            std::atomic<bool>&         quit;
            std::thread&               timer;
            TerminalLayer&             terminal;
            TerminalLayer*&            terminal_slot;
            ftxui::ScreenInteractive*& screen_slot;

            ~RunLoopExitGuard() {
                quit.store(true);
                terminal.leaveBracketedPaste();
                if (timer.joinable()) {
                    timer.join();
                }
                terminal_slot = nullptr;
                screen_slot   = nullptr;
                terminal.leaveRawMode();
            }
        } exit_guard{quit_, timer, terminal, terminal_, screen_};

        screen.Loop(component);
        return 0;
    }

    SupervisorRunOptions options_;
    UiModel model_;
    // 60-D10/D13: the viewed transcript's last-measured content/viewport rows,
    // filled by `build_ui` and applied to `viewed()->scroll` in the same frame.
    TranscriptMetrics scroll_metrics_;
    // Last built FTXUI tree/size, retained so a mouse selection can be extracted
    // without waiting for the next draw.
    ftxui::Element   last_rendered_ui_;
    TerminalSize     last_rendered_size_{};
    bool             mouse_selection_active_ = false;
    int              mouse_selection_start_x_ = 0;
    int              mouse_selection_start_y_ = 0;
    int              mouse_selection_end_x_ = 0;
    int              mouse_selection_end_y_ = 0;
    std::string      last_selection_text_;
    UiEventAdapter adapter_;
    // 48-D2 test seam: counts `cancelActive()` invocations so the Esc-Esc
    // integration test can assert exactly one cancel is submitted. Inert in
    // production (never read outside the harness).
    std::size_t agent_cancel_count_ = 0;
    // 66-D3: bracketed-paste reassembly (UI thread only). While `paste_active_`
    // every event is literal paste content; the buffer flushes as one bulk
    // insert on the close marker.
    bool                                   paste_active_ = false;
    std::string                            paste_buffer_;
    std::chrono::steady_clock::time_point  paste_last_event_at_{};
    CommandRegistry registry_;
    std::string preferred_model_;
    // 45-D6.11: set once when the daemon reports `mcp.status` unavailable, so
    // `/mcp` never retries (45-F19). UI thread only.
    bool mcp_disabled_ = false;
    // 45-D9.6: the pending preference for the next `session.create`; never the
    // active composition (45-I28). UI thread only.
    std::string preferred_agent_;
    // 45-D9.10: set once when the daemon cannot serve the agent RPCs, so the
    // surface is disabled without a retry loop. UI thread only.
    bool agents_disabled_ = false;
    // 45-D9.9: one-shot notices so repeated Tabs do not spam the ring.
    bool agent_empty_noticed_     = false;
    bool agent_no_others_noticed_ = false;
    // 45-D9 test seam: canned `agent.list`/`agent.select` replies installed by
    // the harness, so the async cycle path is drivable without a live daemon.
    bool           agent_replies_installed_ = false;
    nlohmann::json agent_list_reply_        = nlohmann::json::object();
    int            agent_list_error_        = 0;
    nlohmann::json agent_select_reply_      = nlohmann::json::object();
    int            agent_select_error_      = 0;
    std::map<WorkspaceId, SupervisorWorkspace> specs_;
    // Last `Dead` reason surfaced per workspace, so a reconnect storm does not
    // flood the notice ring.
    std::map<WorkspaceId,
             std::pair<std::string, std::chrono::steady_clock::time_point>>
        last_link_notice_;
    // Coalesces auto-respawn attempts for a watched workspace whose daemon
    // died, so a reconnect storm does not spawn a daemon per attempt.
    std::map<WorkspaceId, std::chrono::steady_clock::time_point> last_dead_ensure_;
    // Ctrl+D is an explicit stop, not a crash: do not let the watched-daemon
    // auto-respawn fight the user. Cleared by any explicit start request.
    std::set<WorkspaceId> explicitly_stopped_;
    std::map<WorkspaceId, std::unique_ptr<SupervisorConnection>> connections_;
    // 58-I22/A5: the children the view currently tracks, each mapped to the
    // workspace it was materialized in (recorded at track time, so a drop after
    // an eviction still resolves the right connection). Maintained only by
    // `sync_subagent_subscriptions`.
    std::map<SessionId, WorkspaceId> viewed_children_;
    std::map<WorkspaceId, std::string> pending_creates_;
    // `/new <dir>` asked for a session in a workspace whose link was not yet
    // `Attached`. Consumed by `on_link_state`; the create is submitted before
    // `refresh_sessions` so its auto-create branch cannot claim the slot first.
    std::set<WorkspaceId> pending_new_session_;
    // `/image` staging: encoded images waiting for the session's next prompt.
    // Keyed by session so switching sessions cannot leak an attachment, and
    // consumed (erased) exactly when that prompt is submitted. UI thread only.
    std::map<SessionId, std::vector<StagedImage>> staged_images_;
    // 49 test seams: per-workspace `ensure_workspace_running` invocations and
    // per-method `submit_to` invocations, so the lazy path can be asserted
    // without a live daemon. Inert in production.
    std::map<WorkspaceId, std::size_t> ensure_call_counts_;
    std::map<std::string, std::size_t> submitted_method_counts_;
    // 51-D4.5: the junction set read at Ctrl+D arm time for a workspace target,
    // used by the registry-only cascade at confirm.
    std::vector<WorkspaceSessionRecord> pending_workspace_delete_junctions_;
    // 51-D4 test seam: the last params submitted per method, so the delete RPC's
    // `only_if_empty`/`force` flags are assertable. Inert in production.
    std::map<std::string, nlohmann::json> last_method_params_;
    std::optional<SupervisorPresence> presence_;
    std::unique_ptr<DaemonSetScanner> scanner_;
    std::chrono::steady_clock::time_point last_presence_tick_{};
    std::mutex action_mutex_;
    std::deque<std::function<void()>> actions_;
    ftxui::ScreenInteractive* screen_ = nullptr;
    // `/image` URL fetch workers (UI-thread-created, joined in the destructor
    // after `image_fetch_cancel_` is set). Declared after `action_mutex_`,
    // `actions_` and `screen_` so those members outlive the vector during
    // teardown; the explicit destructor joins every worker before either.
    std::vector<std::thread> image_fetches_;
    std::atomic<bool>        image_fetch_cancel_{false};
    // `!command` user-shell workers. Cancelled before join at teardown; they
    // never touch the app after the cancel check.
    std::vector<std::thread> shell_workers_;
    CancellationSource       shell_cancel_;
    // Cached `@` completion index (workspace-relative); rebuilt when the active
    // workspace root changes.
    std::vector<MentionFile> mention_index_;
    std::string              mention_index_root_;
    // 66-D9: the run loop's terminal layer, so the subprocess-editor hand-off can
    // suspend/re-arm bracketed paste. UI-thread only; set in `run_loop` and
    // cleared by `RunLoopExitGuard`. Null in tests without a terminal.
    TerminalLayer* terminal_ = nullptr;
    // 59-D7: the terminal width of the last render, used to wrap the composer
    // draft for vertical caret motion. The renderer refreshes it every frame; the
    // default keeps key handling sane before the first frame (and in tests).
    int composer_terminal_width_ = 80;
    // 46-D13 test seam: overrides the terminal hand-off around the prompt
    // editor. Production leaves it null and uses `screen_->WithRestoredIO`.
    std::function<void(const std::function<void()>&)> with_restored_io_;
    // 22 §4.2 (SW26): declared after `action_mutex_`/`actions_`/`screen_` so
    // reverse destruction stops+joins the catalog worker before them even if
    // the explicit destructor join is bypassed.
    std::unique_ptr<SessionCatalogReader> catalog_;
    // 22 §5.1 (SW24, SW26): the owned spawn worker and its queue. Declared after
    // `action_mutex_`/`actions_`/`screen_` for the same reverse-destruction
    // reason (the worker's completion action locks `action_mutex_`).
    std::jthread              ensure_worker_;
    std::mutex                ensure_mutex_;
    std::condition_variable   ensure_cv_;
    std::deque<EnsureRequest> ensure_requests_;
    std::set<WorkspaceId>     ensure_in_flight_;
    std::map<WorkspaceId, SessionId> pending_resume_;
    // 46-D7 (G2-H1; refcounted Rev 5 / O-M6; guarded Rev 6 / NEW-1): a
    // per-workspace count of outstanding resumes. Incremented only in
    // `resume_after_attach` and released only at the two genuine resume
    // terminals through `release_resume`. `recover_unknown_session` must never
    // touch it: it has non-resume callers that never incremented, and an
    // unguarded decrement would wrap a zero entry to `SIZE_MAX` and close the
    // gate forever. The gate is `count(workspace) == 0`.
    std::map<WorkspaceId, std::size_t> resume_in_flight_;
    // 97-D7: workspaces for which this supervisor has already chosen between
    // joining a live session and creating one. Once decided, a later
    // `session.list` refresh (e.g. after the active session is deleted) creates
    // instead of joining a different pre-existing session.
    std::set<WorkspaceId> attach_decided_;
    // 77-D4: authoritative per-session daemon turn status ("Idle" | "Running")
    // recorded from the session.resume reply. Read after every applied replay
    // envelope (OL-X3), at replay completion, and at the expiry escape. UI thread.
    std::map<SessionId, std::string> daemon_turn_status_;
    // 79-F11: the session whose `session.rewind_targets` read is in flight; a
    // stale reply is dropped when the focused session changed.
    std::optional<SessionId> rewind_query_;
    std::optional<std::pair<SessionId, TurnId>> restore_query_;
    // 46-D7 test seam (N6): canned `session.list` replies installed by the
    // harness, so the focus/create/resume decision is drivable without a daemon.
    bool           session_list_replies_installed_ = false;
    nlohmann::json session_list_reply_             = nlohmann::json::array();
    int            session_list_error_             = 0;
    // 46-D7 test seam (N6): canned per-method replies installed by the harness,
    // so the resume/prompt failure terminals are drivable without a daemon.
    std::map<std::string, SupervisorReply> method_replies_;
    std::atomic<bool> quit_{false};
    // RB-17/RB-18: set on the UI thread after every `adapter_.onTick` and read by
    // the frame timer. True only while the flash or the reasoning spinner is
    // animating, so the timer posts a repaint only when the screen can change.
    std::atomic<bool> animation_active_{false};
    // 77-D3/N1: true while any session is opening. Set by `beginOpening`; read by
    // the timer thread (hence atomic) and recomputed by `expire_openings`.
    std::atomic<bool> opening_pending_{false};
    // 77-D3/N1: the last time the timer posted an expiry task (timer thread in
    // production, the UI thread in the `opening_expiry_tick` test seam).
    std::chrono::steady_clock::time_point last_opening_post{};
    // RB-18: true while the `/resume` History overlay is open. Read by the
    // catalog worker so it keeps delivering snapshots (fresh relative ages) only
    // while they are on screen; closed, unchanged snapshots are dropped.
    std::atomic<bool> catalog_visible_{false};
    // 18 §4.3 (M9/C1): written on the UI thread (open/close) and read on the
    // pump thread (reply early-out), so it MUST be atomic. It guards no other
    // memory; relaxed ordering is provably sufficient (see context_request.hpp).
    std::atomic<std::uint64_t> context_generation_{0};
    // RB-12/RB-18: composer snapshot while a modal is up, and the steady-clock
    // instant the modal closed. Printable input is dropped only while
    // `now - modal_closed_at_ < kModalTailWindow`, so the guard self-expires
    // without a repaint and never swallows later deliberate typing.
    std::optional<ModalComposerSnapshot>                 modal_composer_snapshot_;
    std::optional<std::chrono::steady_clock::time_point> modal_closed_at_;
    std::chrono::steady_clock::time_point last_tick_ = std::chrono::steady_clock::now();

    // RB-12 addendum (2026-09-17): test-only capture of the last permission
    // dialog resolution, read back through `SupervisorHarnessImpl`. The only
    // writer is `resolve_dialog`, so it stays empty on every other path.
    std::optional<std::pair<payload::PermissionDecisionKind, GrantScope>> last_dialog_resolution_;
};

// 22 §10.1/§10.2: additive test-only seam. Production reaches `SupervisorApp`
// only through `run_supervisor`; the deferred pinned tests (SW-U12/U13/U14/U18/
// U19, SW-I9/I10) drive the same private methods through this peer.
class SupervisorHarnessImpl final : public SupervisorHarness {
public:
    explicit SupervisorHarnessImpl(SupervisorRunOptions options)
        : app_(std::move(options)) {
        app_.ensure_worker_ =
            std::jthread([this](std::stop_token stop) { app_.ensure_worker_loop(stop); });
    }

    void ensure_workspace_running(const WorkspaceId& workspace,
                                  const SessionId& resume) override {
        app_.ensure_workspace_running(workspace, resume);
    }

    void on_scan(std::vector<SupervisorWorkspace> live) override {
        app_.on_scan(std::move(live));
    }

    void evict_dead_workspaces(const std::set<WorkspaceId>& live_ids) override {
        app_.evict_dead_workspaces(live_ids);
    }

    void on_link_state(const WorkspaceId& workspace, SupervisorLinkState state,
                       std::string detail) override {
        app_.on_link_state(workspace, state, std::move(detail));
    }

    void apply_resume_success(const WorkspaceId& workspace, const SessionId& session) override {
        app_.apply_resume_success(workspace, session);
    }

    void apply_create_reply(const WorkspaceId& workspace, const SessionId& session,
                            std::string error) override {
        app_.apply_create_reply(workspace, session, std::move(error));
    }

    void activate_session(const WorkspaceId& workspace, const SessionId& session) override {
        app_.activate_session(workspace, session);
    }

    void recover_unknown_session(const WorkspaceId& workspace,
                                 const SessionId& session) override {
        app_.recover_unknown_session(workspace, session);
    }

    void drain_actions() override { app_.drain(); }

    // 81-D4: the hook name is retained; its body now opens the dashboard.
    void open_switcher() override { app_.open_dashboard(); }

    void submit(std::string text) override { app_.submit(text); }

    void register_presence() override { app_.register_presence(); }

    void begin_exit(bool allow_prompt) override { app_.begin_exit(allow_prompt); }

    [[nodiscard]] std::size_t ensure_call_count(const WorkspaceId& workspace) const override {
        const auto it = app_.ensure_call_counts_.find(workspace);
        return it == app_.ensure_call_counts_.end() ? 0 : it->second;
    }

    [[nodiscard]] std::size_t submitted_count(const std::string& method) const override {
        const auto it = app_.submitted_method_counts_.find(method);
        return it == app_.submitted_method_counts_.end() ? 0 : it->second;
    }

    [[nodiscard]] std::optional<nlohmann::json> last_submitted_params(
        const std::string& method) const override {
        const auto it = app_.last_method_params_.find(method);
        if (it == app_.last_method_params_.end()) {
            return std::nullopt;
        }
        return std::make_optional(it->second);
    }

    [[nodiscard]] const std::map<WorkspaceId, std::string>& pending_creates() const override {
        return app_.pending_creates_;
    }

    void install_prompt_editor_io() override {
        app_.with_restored_io_ = [](const std::function<void()>& run) { run(); };
    }

    void install_bracketed_paste_terminal(int out_fd) override {
        test_terminal_ = std::make_unique<TerminalLayer>(STDIN_FILENO, out_fd);
        test_terminal_->enterBracketedPaste();
        app_.terminal_ = test_terminal_.get();
    }

    bool dispatch_command_line(const std::string& line) override {
        return app_.dispatch_command(line);
    }

    void start_catalog_with(WorkspaceCatalogSource source,
                            std::chrono::milliseconds refresh_interval) override {
        app_.catalog_ = std::make_unique<SessionCatalogReader>(
            std::move(source),
            [this](SessionCatalogSnapshot snapshot) {
                app_.enqueue([this, snapshot = std::move(snapshot)]() mutable {
                    app_.on_catalog_snapshot(std::move(snapshot));
                });
            },
            refresh_interval);
        app_.catalog_->start();
    }

    void refresh_catalog_now() override {
        if (app_.catalog_ != nullptr) {
            app_.catalog_->refreshNow();
        }
    }

    void on_catalog_snapshot(SessionCatalogSnapshot snapshot) override {
        app_.on_catalog_snapshot(std::move(snapshot));
    }

    void forget_session_state(const SessionId& session) override {
        app_.model_.sessions.erase(session);
    }

    void seed_pending_resume(const WorkspaceId& workspace, const SessionId& session) override {
        app_.pending_resume_[workspace] = session;
    }

    void seed_ensure_in_flight(const WorkspaceId& workspace) override {
        app_.ensure_in_flight_.insert(workspace);
    }

    void seed_workspace(const WorkspaceModel& workspace) override {
        app_.model_.workspaces[workspace.id] = workspace;
    }

    void seed_active_workspace(const WorkspaceModel& workspace) override {
        app_.model_.workspaces[workspace.id] = workspace;
        app_.model_.activeWorkspaceId = workspace.id;
    }

    void install_agent_replies(nlohmann::json list_result, int list_error,
                               nlohmann::json select_result, int select_error) override {
        app_.agent_replies_installed_ = true;
        app_.agent_list_reply_        = std::move(list_result);
        app_.agent_list_error_        = list_error;
        app_.agent_select_reply_      = std::move(select_result);
        app_.agent_select_error_      = select_error;
    }

    void install_session_list_reply(nlohmann::json result, int error) override {
        app_.session_list_replies_installed_ = true;
        app_.session_list_reply_             = std::move(result);
        app_.session_list_error_             = error;
    }

    void install_method_reply(std::string method, nlohmann::json result, int error) override {
        SupervisorReply canned;
        canned.ok         = error == 0;
        canned.result     = std::move(result);
        canned.error_code = error;
        canned.error      = canned.ok ? std::string{} : "stubbed error";
        app_.method_replies_[std::move(method)] = std::move(canned);
    }

    void install_method_error_reply(std::string method, int error_code,
                                    std::string error) override {
        app_.method_replies_[std::move(method)] =
            SupervisorReply{false, nlohmann::json{}, error_code, std::move(error)};
    }

    void seed_resume_in_flight(const WorkspaceId& workspace) override {
        ++app_.resume_in_flight_[workspace];
    }

    [[nodiscard]] const std::map<WorkspaceId, std::size_t>& resume_in_flight()
        const override {
        return app_.resume_in_flight_;
    }

    void drop_connection(const WorkspaceId& workspace) override {
        const auto it = app_.connections_.find(workspace);
        if (it != app_.connections_.end()) {
            it->second->stop();
        }
    }

    void open_permission_dialog(const SessionId& session, const PermissionRequestId& request,
                                std::string tool, std::string summary,
                                bool force_ask,
                                std::optional<std::string> add_root) override {
        app_.last_dialog_resolution_.reset();
        app_.model_.dialog.open    = true;
        app_.model_.dialog.session = session;
        app_.model_.dialog.request = request;
        app_.model_.dialog.tool    = std::move(tool);
        app_.model_.dialog.summary = std::move(summary);
        app_.model_.dialog.force_ask = force_ask;
        app_.model_.dialog.add_root  = std::move(add_root);
        app_.model_.dialog.selected = force_ask ? 1 : 0;
        // 81-D13: record the interrupted mode so the resolve restores it.
        app_.model_.dialog.prev_mode = app_.model_.mode;
        app_.model_.mode = UiMode::Dialog;
    }

    void set_terminal_width(int width) override {
        app_.composer_terminal_width_ = width;
    }

    bool dispatch_event(ftxui::Event event) override {
        return app_.handle_event(std::move(event));
    }

    bool dispatch_key(const std::string& key) override {
        if (key == "up") {
            return app_.handle_event(ftxui::Event::ArrowUp);
        }
        if (key == "down") {
            return app_.handle_event(ftxui::Event::ArrowDown);
        }
        if (key == "left") {
            return app_.handle_event(ftxui::Event::ArrowLeft);
        }
        if (key == "right") {
            return app_.handle_event(ftxui::Event::ArrowRight);
        }
        if (key == "ctrl-left") {
            return app_.handle_event(ftxui::Event::ArrowLeftCtrl);
        }
        if (key == "ctrl-right") {
            return app_.handle_event(ftxui::Event::ArrowRightCtrl);
        }
        if (key == "enter") {
            return app_.handle_event(ftxui::Event::Return);
        }
        if (key == "escape") {
            return app_.handle_event(ftxui::Event::Escape);
        }
        if (key == "backspace") {
            return app_.handle_event(ftxui::Event::Backspace);
        }
        if (key == "delete") {
            return app_.handle_event(ftxui::Event::Delete);
        }
        if (key == "tab") {
            return app_.handle_event(ftxui::Event::Tab);
        }
        if (key == "tab-reverse") {
            return app_.handle_event(ftxui::Event::TabReverse);
        }
        if (key == "ctrl-c") {
            return app_.handle_event(ftxui::Event::CtrlC);
        }
        if (key == "ctrl-n") {
            return app_.handle_event(ftxui::Event::CtrlN);
        }
        if (key == "ctrl-d") {
            return app_.handle_event(ftxui::Event::CtrlD);
        }
        if (key == "ctrl-q") {
            return app_.handle_event(ftxui::Event::CtrlQ);
        }
        if (key == "ctrl-s") {
            return app_.handle_event(ftxui::Event::CtrlS);
        }
        if (key == "ctrl-t") {
            return app_.handle_event(ftxui::Event::CtrlT);
        }
        if (key == "ctrl-o") {
            return app_.handle_event(ftxui::Event::CtrlO);
        }
        if (key == "ctrl-up") {
            return app_.handle_event(ftxui::Event::ArrowUpCtrl);
        }
        if (key == "ctrl-down") {
            return app_.handle_event(ftxui::Event::ArrowDownCtrl);
        }
        if (key == "ctrl-v") {
            return app_.handle_event(ftxui::Event::CtrlV);
        }
        if (key == "page-up") {
            return app_.handle_event(ftxui::Event::PageUp);
        }
        if (key == "page-down") {
            return app_.handle_event(ftxui::Event::PageDown);
        }
        if (key == "ctrl-home") {
            return app_.handle_event(ftxui::Event::Special("\x1b[1;5H"));
        }
        if (key == "ctrl-end") {
            return app_.handle_event(ftxui::Event::Special("\x1b[1;5F"));
        }
        if (key == "shift-up") {
            return app_.handle_event(ftxui::Event::Special("\x1b[1;2A"));
        }
        if (key == "shift-down") {
            return app_.handle_event(ftxui::Event::Special("\x1b[1;2B"));
        }
        if (key == "shift-page-up") {
            return app_.handle_event(ftxui::Event::Special("\x1b[5;2~"));
        }
        if (key == "shift-page-down") {
            return app_.handle_event(ftxui::Event::Special("\x1b[6;2~"));
        }
        if (key == "wheel-up" || key == "wheel-down") {
            ftxui::Mouse mouse;
            mouse.button = key == "wheel-up" ? ftxui::Mouse::WheelUp
                                             : ftxui::Mouse::WheelDown;
            mouse.motion = ftxui::Mouse::Pressed;
            return app_.handle_event(ftxui::Event::Mouse("", mouse));
        }
        if (key == "ctrl-p") {
            return app_.handle_event(ftxui::Event::CtrlP);
        }
        if (key == "ctrl-e") {
            return app_.handle_event(ftxui::Event::CtrlE);
        }
        return app_.handle_event(ftxui::Event::Character(key));
    }

    [[nodiscard]] std::optional<std::pair<payload::PermissionDecisionKind, GrantScope>>
    last_dialog_resolution() const override {
        return app_.last_dialog_resolution_;
    }

    void open_exit_prompt(const std::vector<WorkspaceId>& orphaning) override {
        app_.open_exit_prompt(orphaning);
    }

    [[nodiscard]] bool quit_requested() const override { return app_.quit_.load(); }

    [[nodiscard]] const UiModel& model() const override { return app_.model_; }
    [[nodiscard]] UiModel& mutable_model() override { return app_.model_; }
    [[nodiscard]] std::size_t cancel_count() const override {
        return app_.agent_cancel_count_;
    }
    [[nodiscard]] const std::set<WorkspaceId>& ensure_in_flight() const override {
        return app_.ensure_in_flight_;
    }
    [[nodiscard]] const std::map<WorkspaceId, SessionId>& pending_resume() const override {
        return app_.pending_resume_;
    }
    [[nodiscard]] bool has_connection(const WorkspaceId& workspace) const override {
        return app_.connections_.count(workspace) != 0;
    }
    [[nodiscard]] std::optional<std::string> spec_boot_id(
        const WorkspaceId& workspace) const override {
        const auto spec = app_.specs_.find(workspace);
        if (spec == app_.specs_.end()) {
            return std::nullopt;
        }
        return spec->second.boot_id;
    }
    [[nodiscard]] bool worker_joinable() const override { return app_.ensure_worker_.joinable(); }

    void feed_session_envelope(const WorkspaceId& workspace,
                               const protocol::SessionEnvelope& envelope) override {
        app_.adapter_.onSessionEnvelope(workspace, envelope);
    }

    void deliver_host_notice(const WorkspaceId& workspace,
                             const protocol::HostNotice& notice) override {
        if (notice.kind == protocol::HostNoticeKind::SessionClosed && notice.session.has_value()) {
            if (SupervisorConnection* connection = app_.connection_for(workspace);
                connection != nullptr) {
                connection->untrack(*notice.session);
            }
        }
        app_.adapter_.onHostNotice(workspace, notice);
        if (notice.kind == protocol::HostNoticeKind::SessionClosed && notice.session.has_value()) {
            app_.reconcile_subagent_path_for(*notice.session, "closed");
        }
    }

    void deliver_subscribe_error(const SessionId& session, const std::string& detail) override {
        app_.handle_subscribe_error(session, detail);
    }

    void feed_sink_envelope(const WorkspaceId& workspace,
                            const protocol::SessionEnvelope& envelope, bool replay,
                            std::optional<protocol::EventCursor> cursor) override {
        app_.handle_sink_envelope(workspace, envelope, replay, cursor);
        app_.drain();
    }

    void deliver_sink_notice(const WorkspaceId& workspace,
                             const protocol::HostNotice& notice) override {
        app_.handle_sink_notice(workspace, notice);
        app_.drain();
    }

    void set_daemon_turn_status(const SessionId& session, std::string status) override {
        app_.set_daemon_turn_status(session, std::move(status));
        app_.drain();
    }

    void resume_after_attach(const WorkspaceId& workspace,
                             const SessionId& session) override {
        app_.resume_after_attach(workspace, session);
    }

    bool opening_expiry_tick(std::chrono::steady_clock::time_point now) override {
        return app_.maybe_post_opening_expiry(
            now, [this](std::function<void()> expiry) { expiry(); });
    }

    void apply_session_deleted(const WorkspaceId& workspace, const SessionId& session) override {
        app_.apply_session_deleted(workspace, session, std::nullopt);
    }

    void select_history(const SwitcherCursor& cursor) override {
        app_.select_history(cursor);
    }

    [[nodiscard]] std::size_t viewed_children_count() const override {
        return app_.viewed_children_.size();
    }

    [[nodiscard]] std::optional<WorkspaceId> viewed_child_workspace(
        const SessionId& id) const override {
        const auto it = app_.viewed_children_.find(id);
        if (it == app_.viewed_children_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    [[nodiscard]] std::size_t subscribe_request_count(
        const WorkspaceId& workspace) const override {
        const auto it = app_.connections_.find(workspace);
        return it == app_.connections_.end() ? 0 : it->second->subscribe_requests();
    }

    [[nodiscard]] std::size_t unsubscribe_request_count(
        const WorkspaceId& workspace) const override {
        const auto it = app_.connections_.find(workspace);
        return it == app_.connections_.end() ? 0 : it->second->unsubscribe_requests();
    }

private:
    SupervisorApp app_;
    // 66-D9 test seam; declared after `app_` so it is destroyed first, leaving
    // `app_.terminal_` non-owning and never read during teardown.
    std::unique_ptr<TerminalLayer> test_terminal_;
};

} // namespace

std::unique_ptr<SupervisorHarness> make_supervisor_harness(SupervisorRunOptions options) {
    return std::make_unique<SupervisorHarnessImpl>(std::move(options));
}

int run_supervisor(const SupervisorRunOptions& options) {
    SupervisorApp app(options);
    return app.run();
}

} // namespace ymh::ui
