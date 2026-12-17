#pragma once

// TerminalLayer: thin low-level terminal handling beneath FTXUI (10 §8.3, §20.19).
//
// `enterRawMode()` clears `IXON` so `Ctrl+S`/`Ctrl+Q` reach the application
// (U17, §7.4). The termios state is restored by an RAII guard on every exit path.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <termios.h>

// 68-D3/D6: `ui.color = auto|always|never`, defined with the config schema
// (`ymh/config/config.hpp`); forward-declared here so this low-level header does
// not pull the whole config header.
namespace ymh {
enum class ColorMode : std::uint8_t;
}

namespace ymh::ui {

// 68-D5/68-I9: every field is assigned explicitly by `detect_capabilities`; the
// in-class defaults are deliberately conservative (false), so a
// default-constructed set is monochrome rather than accidentally "colour on".
struct TerminalCapabilities {
    bool trueColor = false;
    bool color256 = false;
    // 68-D1: at least 8 colours — the gate `make_theme` now receives. A
    // truecolor terminal implies 256 colours implies this (68-I8).
    bool color = false;
    // Not probed today (reserved); UTF-8 output is assumed.
    bool mouse = false;
    bool unicode = true;
};

// 68-D1/D2/D4/68-I6: the pure detection inputs. `detect_capabilities` never
// touches the process environment or spawns a process, so every colour rule is
// hermetic; `TerminalLayer::capabilities()` is the only caller that reads the
// colour environment.
struct TerminalEnv {
    std::string_view term;
    std::string_view colorterm;
    std::string_view no_color;
};

// 68-D1: any non-empty `TERM` other than `dumb` is at least an 8-colour
// terminal; `COLORTERM=truecolor|24bit` upgrades the tiers. 68-D2: an empty or
// `dumb` `TERM` is monochrome (and `dumb` beats a contradictory `COLORTERM`).
// 68-D4: a non-empty `NO_COLOR` disables colour. 68-I8 keeps the tiers monotone.
[[nodiscard]] TerminalCapabilities detect_capabilities(const TerminalEnv& env) noexcept;

// 68-D3/68-I4/68-I5: apply the `ui.color` override on top of detection.
// `Always` forces colour even on a `dumb`/`NO_COLOR` terminal (the PuTTY escape
// hatch); `Never` forces monochrome even on a truecolor terminal; `Auto`
// returns `caps.color`.
[[nodiscard]] bool resolve_color(const TerminalCapabilities& caps, ColorMode mode) noexcept;

struct TerminalSize {
    int width = 80;
    int height = 24;
};

// 66-D2: bracketed paste (DECSET/DECRST 2004). The enable sequence asks the
// terminal to wrap every paste in `ESC [ 200 ~` … `ESC [ 201 ~`, so pasted
// newlines are no longer indistinguishable from a pressed Return. Emitted only
// on a tty; terminals that do not implement the private mode ignore it, so the
// emission is unconditional (no capability probe — DECSET 2004 is not
// introspectable and a false negative would reintroduce the bug).
inline constexpr std::string_view kBracketedPasteEnable  = "\x1b[?2004h";
inline constexpr std::string_view kBracketedPasteDisable = "\x1b[?2004l";

// Writes the DECSET/DECRST 2004 sequence to `out_fd`, looping over partial
// writes and retrying `EINTR`. Returns `true` only when the whole sequence was
// written. `fd < 0` is a no-op returning `false`.
[[nodiscard]] bool write_bracketed_paste(bool enabled, int out_fd) noexcept;

// Clipboard support. Copy uses the OSC 52 terminal sequence (works over SSH
// and inside tmux when the outer terminal allows it). `osc52_sequence` encodes
// `text` as base64 and returns the complete `ESC ] 52 ; c ; ... ST` sequence;
// `write_clipboard` writes it to `out_fd`, looping over partial writes.
[[nodiscard]] std::string base64_encode(std::string_view input);
[[nodiscard]] std::string osc52_sequence(std::string_view text);
[[nodiscard]] bool write_clipboard(std::string_view text, int out_fd) noexcept;
[[nodiscard]] bool copy_to_system_clipboard(std::string_view text);

// Best-effort system clipboard read for Ctrl+V / Shift+Insert when the
// terminal does not deliver a bracketed paste. Tries `pbpaste`, `wl-paste`,
// `xclip`, then `xsel`; returns nullopt when no tool/display is available or
// the command fails/times out. Never invokes a shell.
[[nodiscard]] std::optional<std::string> read_system_clipboard();

class TerminalLayer;

// 66-D9: RAII suspension of DECSET 2004 for the window a subprocess that cannot
// parse bracketed-paste markers (`$EDITOR`) is running. Construction emits DECRST
// when paste is active; destruction re-arms DECSET. **Idempotent**: an inactive
// layer (or a null layer) is neither changed nor armed, so an editor hand-off in
// a non-tty/test host is a no-op.
class BracketedPasteSuspension {
public:
    explicit BracketedPasteSuspension(TerminalLayer* layer) noexcept;
    ~BracketedPasteSuspension();

    BracketedPasteSuspension(const BracketedPasteSuspension&) = delete;
    BracketedPasteSuspension& operator=(const BracketedPasteSuspension&) = delete;
    BracketedPasteSuspension(BracketedPasteSuspension&&) = delete;
    BracketedPasteSuspension& operator=(BracketedPasteSuspension&&) = delete;

    [[nodiscard]] bool suspended() const noexcept { return was_active_; }

private:
    TerminalLayer* layer_ = nullptr;
    bool           was_active_ = false;
};

class TerminalLayer {
public:
    explicit TerminalLayer(int fd);
    // 66-D9: the bracketed-paste sequence is emitted on `out_fd` (default stdout,
    // the production case); the split lets a test drive the lifecycle against a
    // pty slave without redirecting the process stdout.
    TerminalLayer(int fd, int out_fd);
    ~TerminalLayer();

    TerminalLayer(const TerminalLayer&) = delete;
    TerminalLayer& operator=(const TerminalLayer&) = delete;
    TerminalLayer(TerminalLayer&&) = delete;
    TerminalLayer& operator=(TerminalLayer&&) = delete;

    void enterRawMode();
    void leaveRawMode();
    [[nodiscard]] bool rawMode() const noexcept { return raw_; }

    // Bracketed-paste lifecycle (66-D2). `enterBracketedPaste` emits DECSET 2004
    // on `out_fd_` (stdout in production) and is a no-op when that fd is not a
    // tty; the destructor (and `leaveBracketedPaste`) restores DECRST 2004 on
    // every exit path.
    bool enterBracketedPaste();
    void leaveBracketedPaste();
    [[nodiscard]] bool bracketedPasteActive() const noexcept { return paste_; }

    // Writes one BEL to `out_fd_` when it is a tty. Used by the UI on a live
    // Notification event; never called from a tool (the daemon has no tty).
    [[nodiscard]] bool ringBell() noexcept;

    // Copies `text` to the clipboard with OSC 52 on the output fd.
    [[nodiscard]] bool copyToClipboard(std::string_view text) noexcept;

    [[nodiscard]] TerminalSize size() const;
    [[nodiscard]] TerminalCapabilities capabilities() const;

    [[nodiscard]] static std::optional<termios> snapshot(int fd);
    [[nodiscard]] static bool ixon_disabled(const termios& state) noexcept;

private:
    int               fd_;
    int               out_fd_;
    bool              raw_ = false;
    bool              paste_ = false;
    std::optional<termios> saved_;
};

} // namespace ymh::ui
