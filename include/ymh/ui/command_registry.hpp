#pragma once

// Supervisor-local slash-command registry (10 §8.2 refinement). Commands are a
// UI-only affordance: a handler mutates the presentation model through the
// `CommandContext` callbacks and never touches the wire or the event log.

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "ymh/ui/ui_model.hpp"

namespace ymh::ui {

struct CommandContext {
    explicit CommandContext(UiModel& model) : model(model) {}

    UiModel&                                model;
    SessionUiState*                         session = nullptr;
    std::function<void()>                   request_exit;
    std::function<void()>                   create_session;
    // `/new [dir]`: empty args keep the active workspace. A non-empty tail is
    // resolved by the supervisor against the active workspace root and the
    // session is created in (and, when needed, the daemon is started for) that
    // directory. The handler does not append a system entry itself; the
    // supervisor reports resolution failures through the notice ring.
    std::function<void(const std::string&)> create_session_in;
    // 53-D4: `/model` with no args opens the picker; with an arg it validates
    // and applies (or sets `preferred_model_` when no session is live).
    std::function<void()>                   open_model_picker;
    std::function<void(const std::string&)> apply_model;
    std::function<void()>                   compact;
    // 19 §6.1: appends a User rename through the daemon; `args` is the trimmed
    // title. A rejected rename is surfaced by the wired reply lambda.
    std::function<void(const std::string&)> rename_session;
    // Serializes the active session transcript to a markdown file; `args` is the
    // raw command-line tail (`[path] [--edit]`). Returns the notice to surface.
    std::function<std::string(const std::string&)> export_session;
    // 20 §5.8: `/skills [--show NAME]` lists discovered skills (read-only).
    std::function<void(const std::string& args)> skills;
    // 25-D5: `active` selects plan mode; a non-empty `message` is steered as one
    // user message after the selection (so it is composed under plan guidance).
    std::function<void(bool active, const std::string& message)> plan_mode;
    // 18 §4.1: opens the read-only context overlay for the active session.
    std::function<void()> context;
    // 22 §4.3/§4.6 (S2): opens the History catalog overlay (`/resume`).
    std::function<void()> sessions;
    // 78-D1/D2: branches the focused session into a new independent session in
    // the same workspace daemon. `args` is the trimmed command-line tail: empty,
    // or a non-negative integer resolved-view boundary.
    std::function<void(const std::string&)> fork;
    // 119-D17/D38: `/sandbox [mode|policy|preset=NAME]` shows or changes the
    // session's effective knobs (empty args = show).
    std::function<void(const std::string&)> sandbox;
    // 79-D1: opens the rewind picker for the focused session. `args` is the
    // trimmed command-line tail; it is unused today (reserved).
    std::function<void(const std::string&)> rewind;
    // 58-D1/E11: opens the Subagents picker for the viewed session (`/subagents`).
    std::function<void()> subagents;
    // 45-D6/45-D7: read-only informational surfaces. Both are session-less: the
    // handler issues its RPC unconditionally and routes the block to the active
    // session when one is modeled, else to the notice ring.
    std::function<void()> mcp;
    std::function<void()> status;
    // 82-D2: forwards the raw argument tail of `/handoff` to the supervisor,
    // which submits the durable `command.invoke` RPC.
    std::function<void(const std::string&)> handoff;
    // `/image [<path>|clear]`: the supervisor validates and stages the file for
    // the focused session; staged images ride that session's next prompt.
    std::function<void(const std::string&)> image;
    // `/copy [last|all|selection]`: writes transcript text to the clipboard
    // via OSC 52 (and records it for the explicit copy key).
    std::function<void(const std::string&)> copy;
};

// 20 §6.1: the non-static, callable-from-supervisor form of the file-local
// `append_system`. Appends a System conversation entry and marks it dirty.
void append_system_entry(UiModel& model, SessionUiState& state, std::string text);

struct Command {
    std::string name;   // without the leading '/'
    std::string description;
    std::function<void(CommandContext&, const std::string& args)> handler;
    std::vector<std::string> aliases{};   // 25-D12
};

// 45-D8: pure display-name helper. Returns `name(alias1,alias2)` when aliases
// are present, else `name`; for `/exit` it returns "exit(quit)".
[[nodiscard]] std::string command_display_name(const Command& command);

// 46-D5: one completion match. `command` is the owning command; `spelling` is
// the exact string the prefix matched — the canonical name, or the matched
// alias when only an alias matches. Completion inserts `spelling`, so `/q`
// completes to `quit` while `/quit` still resolves to the `exit` command.
struct CompletionCandidate {
    const Command* command = nullptr;
    std::string    spelling;
};

class CommandRegistry {
public:
    void add(Command command);
    [[nodiscard]] const std::vector<Command>& commands() const noexcept { return commands_; }
    [[nodiscard]] const Command* find(const std::string& name) const;
    // 46-D5: matches canonical names first, then aliases; one candidate per
    // command; registration order preserved. An exact-prefix, case-sensitive
    // match (unchanged semantics). `complete()` is retired (46-S1).
    [[nodiscard]] std::vector<CompletionCandidate>
    complete_candidates(std::string_view prefix) const;
    [[nodiscard]] static std::string longest_common_prefix(
        const std::vector<const Command*>& commands);
    // True when `line` is a command line (leading '/'), recognized or not. A
    // system notice is appended either way; non-command lines return false.
    bool dispatch(const std::string& line, CommandContext& context) const;

    [[nodiscard]] static CommandRegistry builtin();

private:
    std::vector<Command> commands_;
};

} // namespace ymh::ui
