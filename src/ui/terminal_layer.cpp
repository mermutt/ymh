#include "ymh/ui/terminal_layer.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include <string_view>

#include "ymh/config/config.hpp"
#include "ymh/core/tty.hpp"

namespace ymh::ui {
namespace {

bool contains(std::string_view haystack, std::string_view needle) noexcept {
    return haystack.find(needle) != std::string_view::npos;
}

std::string_view env_value(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string_view{value} : std::string_view{};
}

} // namespace

TerminalCapabilities detect_capabilities(const TerminalEnv& env) noexcept {
    TerminalCapabilities caps;
    // 68-D4: NO_COLOR (no-color.org) — any non-empty value disables colour.
    if (!env.no_color.empty()) {
        return caps;
    }
    // 68-D2: an unknown or dumb terminal cannot interpret escapes; dumb also
    // beats a contradictory COLORTERM.
    if (env.term.empty() || env.term == "dumb") {
        return caps;
    }
    const bool colorterm_true =
        contains(env.colorterm, "truecolor") || contains(env.colorterm, "24bit");
    caps.color = true;
    caps.trueColor = colorterm_true;
    // 68-I8: truecolor implies 256 colours.
    caps.color256 = colorterm_true || contains(env.term, "256color");
    return caps;
}

bool resolve_color(const TerminalCapabilities& caps, ColorMode mode) noexcept {
    switch (mode) {
        case ColorMode::Always:
            return true;
        case ColorMode::Never:
            return false;
        case ColorMode::Auto:
            break;
    }
    return caps.color;
}

bool write_bracketed_paste(bool enabled, int out_fd) noexcept {
    if (out_fd < 0) {
        return false;
    }
    const std::string_view sequence =
        enabled ? kBracketedPasteEnable : kBracketedPasteDisable;
    const char* cursor    = sequence.data();
    std::size_t remaining = sequence.size();
    while (remaining > 0) {
        const ssize_t written = ::write(out_fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (written == 0) {
            return false;
        }
        cursor += static_cast<std::size_t>(written);
        remaining -= static_cast<std::size_t>(written);
    }
    return true;
}

std::string base64_encode(std::string_view input) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    std::size_t index = 0;
    while (index + 3 <= input.size()) {
        const unsigned int value =
            (static_cast<unsigned int>(static_cast<unsigned char>(input[index])) << 16U) |
            (static_cast<unsigned int>(static_cast<unsigned char>(input[index + 1])) << 8U) |
            static_cast<unsigned int>(static_cast<unsigned char>(input[index + 2]));
        out.push_back(kAlphabet[(value >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(value >> 12U) & 0x3FU]);
        out.push_back(kAlphabet[(value >> 6U) & 0x3FU]);
        out.push_back(kAlphabet[value & 0x3FU]);
        index += 3;
    }
    const std::size_t remaining = input.size() - index;
    if (remaining == 0) {
        return out;
    }
    const unsigned int first =
        static_cast<unsigned int>(static_cast<unsigned char>(input[index])) << 16U;
    if (remaining == 1) {
        out.push_back(kAlphabet[(first >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(first >> 12U) & 0x3FU]);
        out.push_back('=');
        out.push_back('=');
        return out;
    }
    const unsigned int second =
        first | (static_cast<unsigned int>(static_cast<unsigned char>(input[index + 1])) << 8U);
    out.push_back(kAlphabet[(second >> 18U) & 0x3FU]);
    out.push_back(kAlphabet[(second >> 12U) & 0x3FU]);
    out.push_back(kAlphabet[(second >> 6U) & 0x3FU]);
    out.push_back('=');
    return out;
}

std::string osc52_sequence(std::string_view text) {
    std::string sequence = "\x1b]52;c;";
    sequence += base64_encode(text);
    sequence += "\x1b\\";
    return sequence;
}

bool write_clipboard(std::string_view text, int out_fd) noexcept {
    if (out_fd < 0) {
        return false;
    }
    const std::string sequence = osc52_sequence(text);
    const char*       cursor = sequence.data();
    std::size_t       remaining = sequence.size();
    while (remaining > 0) {
        const ssize_t written = ::write(out_fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (written == 0) {
            return false;
        }
        cursor += static_cast<std::size_t>(written);
        remaining -= static_cast<std::size_t>(written);
    }
    return true;
}

namespace {

std::optional<std::string> find_executable(const std::string& name) {
    if (name.find('/') != std::string::npos) {
        return ::access(name.c_str(), X_OK) == 0 ? std::optional<std::string>{name}
                                                 : std::nullopt;
    }
    const char* path = std::getenv("PATH");
    if (path == nullptr) {
        return std::nullopt;
    }
    std::string_view remaining{path};
    while (true) {
        const std::size_t separator = remaining.find(':');
        const std::string_view directory = remaining.substr(0, separator);
        std::string candidate;
        if (!directory.empty()) {
            candidate.assign(directory);
            candidate.push_back('/');
        }
        candidate += name;
        if (::access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
        if (separator == std::string_view::npos) {
            break;
        }
        remaining.remove_prefix(separator + 1);
    }
    return std::nullopt;
}

bool spawn_clipboard_writer(const std::vector<std::string>& argv, std::string_view text) {
    const std::optional<std::string> executable = find_executable(argv.front());
    if (!executable.has_value()) {
        return false;
    }
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) {
        return false;
    }
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return false;
    }
    if (child == 0) {
        ::close(pipe_fds[1]);
        ::setsid();
        const pid_t grandchild = ::fork();
        if (grandchild < 0) {
            ::_exit(1);
        }
        if (grandchild > 0) {
            ::_exit(0);
        }
        ::dup2(pipe_fds[0], STDIN_FILENO);
        if (pipe_fds[0] != STDIN_FILENO) {
            ::close(pipe_fds[0]);
        }
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull != STDERR_FILENO) {
                ::close(devnull);
            }
        }
        std::vector<char*> raw;
        raw.reserve(argv.size() + 1);
        for (const std::string& argument : argv) {
            raw.push_back(const_cast<char*>(argument.c_str()));
        }
        raw.push_back(nullptr);
        ::execvp(executable->c_str(), raw.data());
        ::_exit(127);
    }
    ::close(pipe_fds[0]);
    const int flags = ::fcntl(pipe_fds[1], F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(pipe_fds[1], F_SETFL, flags | O_NONBLOCK);
    }
    sigset_t blocked;
    sigset_t previous;
    ::sigemptyset(&blocked);
    ::sigaddset(&blocked, SIGPIPE);
    (void)::pthread_sigmask(SIG_BLOCK, &blocked, &previous);

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    std::size_t offset = 0;
    bool        ok = true;
    while (offset < text.size()) {
        const ssize_t written =
            ::write(pipe_fds[1], text.data() + offset, text.size() - offset);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                ok = false;
                break;
            }
            const auto remaining_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            struct pollfd descriptor {
                pipe_fds[1], POLLOUT, 0
            };
            const int ready =
                ::poll(&descriptor, 1,
                       static_cast<int>(std::max<std::int64_t>(1, remaining_ms)));
            if (ready > 0 || (ready < 0 && errno == EINTR)) {
                continue;
            }
        }
        ok = false;
        break;
    }
    (void)::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    ::close(pipe_fds[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return ok;
}

std::optional<std::string> run_clipboard_reader(const std::vector<std::string>& argv) {
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) {
        return std::nullopt;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return std::nullopt;
    }
    if (pid == 0) {
        ::close(pipe_fds[0]);
        ::dup2(pipe_fds[1], STDOUT_FILENO);
        if (pipe_fds[1] != STDOUT_FILENO) {
            ::close(pipe_fds[1]);
        }
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            if (devnull != STDERR_FILENO) {
                ::close(devnull);
            }
        }
        std::vector<char*> raw;
        raw.reserve(argv.size() + 1);
        for (const std::string& argument : argv) {
            raw.push_back(const_cast<char*>(argument.c_str()));
        }
        raw.push_back(nullptr);
        ::execvp(raw.front(), raw.data());
        ::_exit(127);
    }
    ::close(pipe_fds[1]);

    constexpr std::size_t          kMaxClipboardBytes = 8u * 1024u * 1024u;
    const auto                     deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    std::string output;
    bool        timed_out = false;
    while (output.size() < kMaxClipboardBytes) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int timeout = static_cast<int>(std::max<std::int64_t>(1, remaining_ms));
        struct pollfd descriptor {
            pipe_fds[0], POLLIN, 0
        };
        const int ready = ::poll(&descriptor, 1, timeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready == 0) {
            timed_out = true;
            break;
        }
        char          buffer[4096];
        const ssize_t read_bytes = ::read(pipe_fds[0], buffer, sizeof(buffer));
        if (read_bytes < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (read_bytes == 0) {
            break;
        }
        output.append(buffer, static_cast<std::size_t>(read_bytes));
    }
    ::close(pipe_fds[0]);
    if (timed_out) {
        ::kill(pid, SIGKILL);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (timed_out || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return std::nullopt;
    }
    if (output.size() > kMaxClipboardBytes) {
        output.resize(kMaxClipboardBytes);
    }
    return output;
}

} // namespace

std::optional<std::string> read_system_clipboard() {
#ifdef __APPLE__
    if (std::optional<std::string> text = run_clipboard_reader({"pbpaste"});
        text.has_value()) {
        return text;
    }
#endif
    if (const char* wayland = std::getenv("WAYLAND_DISPLAY");
        wayland != nullptr && *wayland != '\0') {
        if (std::optional<std::string> text =
                run_clipboard_reader({"wl-paste", "--no-newline"});
            text.has_value()) {
            return text;
        }
    }
    if (const char* display = std::getenv("DISPLAY");
        display != nullptr && *display != '\0') {
        if (std::optional<std::string> text =
                run_clipboard_reader({"xclip", "-selection", "clipboard", "-o"});
            text.has_value()) {
            return text;
        }
        if (std::optional<std::string> text =
                run_clipboard_reader({"xsel", "--clipboard", "--output"});
            text.has_value()) {
            return text;
        }
    }
    return std::nullopt;
}

bool copy_to_system_clipboard(std::string_view text) {
#ifdef __APPLE__
    if (spawn_clipboard_writer({"pbcopy"}, text)) {
        return true;
    }
#endif
    if (const char* wayland = std::getenv("WAYLAND_DISPLAY");
        wayland != nullptr && *wayland != '\0') {
        if (spawn_clipboard_writer({"wl-copy"}, text)) {
            return true;
        }
    }
    if (const char* display = std::getenv("DISPLAY");
        display != nullptr && *display != '\0') {
        if (spawn_clipboard_writer({"xclip", "-selection", "clipboard", "-i"}, text)) {
            return true;
        }
        if (spawn_clipboard_writer({"xsel", "--clipboard", "--input"}, text)) {
            return true;
        }
    }
    return false;
}

TerminalLayer::TerminalLayer(int fd) : TerminalLayer(fd, STDOUT_FILENO) {}

TerminalLayer::TerminalLayer(int fd, int out_fd) : fd_(fd), out_fd_(out_fd) {}

TerminalLayer::~TerminalLayer() {
    leaveBracketedPaste();
    leaveRawMode();
}

bool TerminalLayer::enterBracketedPaste() {
    if (paste_) {
        return true;
    }
    if (::isatty(out_fd_) == 0) {
        return false;
    }
    paste_ = write_bracketed_paste(true, out_fd_);
    return paste_;
}

void TerminalLayer::leaveBracketedPaste() {
    if (!paste_) {
        return;
    }
    (void)write_bracketed_paste(false, out_fd_);
    paste_ = false;
}

bool TerminalLayer::ringBell() noexcept { return write_bell(out_fd_); }

bool TerminalLayer::copyToClipboard(std::string_view text) noexcept {
    return write_clipboard(text, out_fd_);
}

// 66-D9: `was_active_` is the only re-arm gate, so subprocess hand-off on an
// inactive (or null) layer emits nothing and does not arm the mode.
BracketedPasteSuspension::BracketedPasteSuspension(TerminalLayer* layer) noexcept
    : layer_(layer), was_active_(layer != nullptr && layer->bracketedPasteActive()) {
    if (was_active_) {
        layer_->leaveBracketedPaste();
    }
}

BracketedPasteSuspension::~BracketedPasteSuspension() {
    if (was_active_ && layer_ != nullptr) {
        layer_->enterBracketedPaste();
    }
}

std::optional<termios> TerminalLayer::snapshot(int fd) {
    termios state{};
    if (::tcgetattr(fd, &state) != 0) {
        return std::nullopt;
    }
    return state;
}

bool TerminalLayer::ixon_disabled(const termios& state) noexcept {
    return (state.c_iflag & IXON) == 0;
}

void TerminalLayer::enterRawMode() {
    if (raw_) {
        return;
    }
    const std::optional<termios> current = snapshot(fd_);
    if (!current.has_value()) {
        return;
    }
    saved_ = *current;
    termios raw = *current;
    raw.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL | BRKINT | INPCK | ISTRIP));
    raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | ECHONL | ISIG | IEXTEN));
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (::tcsetattr(fd_, TCSANOW, &raw) == 0) {
        raw_ = true;
    }
}

void TerminalLayer::leaveRawMode() {
    if (!raw_) {
        return;
    }
    if (saved_.has_value()) {
        ::tcsetattr(fd_, TCSANOW, &*saved_);
    }
    raw_ = false;
}

TerminalSize TerminalLayer::size() const {
    winsize window{};
    if (::ioctl(fd_, TIOCGWINSZ, &window) != 0 || window.ws_col == 0 || window.ws_row == 0) {
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &window) != 0 || window.ws_col == 0 ||
            window.ws_row == 0) {
            const char* columns = std::getenv("COLUMNS");
            const char* lines = std::getenv("LINES");
            TerminalSize fallback;
            if (columns != nullptr) {
                fallback.width = std::atoi(columns);
            }
            if (lines != nullptr) {
                fallback.height = std::atoi(lines);
            }
            return fallback;
        }
    }
    return TerminalSize{static_cast<int>(window.ws_col), static_cast<int>(window.ws_row)};
}

TerminalCapabilities TerminalLayer::capabilities() const {
    return detect_capabilities(
        TerminalEnv{env_value("TERM"), env_value("COLORTERM"), env_value("NO_COLOR")});
}

} // namespace ymh::ui
