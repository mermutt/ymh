#include "ymh/mcp/mcp_transport.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <curl/curl.h>

#include "ymh/execution/errors.hpp"
#include "ymh/llm/curl_init.hpp"

namespace ymh {
namespace {

std::string sanitize_server_id(std::string_view id) {
    std::string out;
    out.reserve(id.size());
    for (const char c : id) {
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        out.push_back(safe ? c : '_');
    }
    return out.empty() ? std::string{"server"} : out;
}

// 73-D3: resolve a stdio server command the way a shell would. An absolute path
// is used as-is; a bare name is left for execvp/PATH; a relative path (one with
// a parent component, e.g. ".venv/bin/python3") is resolved against the daemon's
// launch directory, not the child's cwd, so a configured relative interpreter or
// venv keeps working after the child chdirs to the workspace root. When the
// relative path does not exist under the launch directory the original value is
// preserved (the child-cwd-relative fallback).
std::string resolve_stdio_command(const std::string& command,
                                  const std::filesystem::path& launch_dir) {
    if (command.empty() || launch_dir.empty()) {
        return command;
    }
    const std::filesystem::path raw{command};
    if (raw.is_absolute() || !raw.has_parent_path()) {
        return command;
    }
    std::error_code error;
    const std::filesystem::path candidate = launch_dir / raw;
    if (std::filesystem::exists(candidate, error) && !error) {
        return candidate.lexically_normal().string();
    }
    return command;
}

std::string trim_copy(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string{text.substr(begin, end - begin)};
}

std::string lower_copy(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

class SseParser {
public:
    bool feed(std::string_view chunk, const std::function<bool(std::string_view)>& on_event) {
        line_.append(chunk.data(), chunk.size());
        std::size_t start = 0;
        while (true) {
            const std::size_t newline = line_.find('\n', start);
            if (newline == std::string::npos) {
                break;
            }
            std::string_view current(line_.data() + start, newline - start);
            if (!current.empty() && current.back() == '\r') {
                current.remove_suffix(1);
            }
            if (!processLine(current, on_event)) {
                line_.erase(0, newline + 1);
                return false;
            }
            start = newline + 1;
        }
        if (start > 0) {
            line_.erase(0, start);
        }
        return true;
    }

    bool finish(const std::function<bool(std::string_view)>& on_event) {
        if (!line_.empty()) {
            std::string_view current{line_};
            if (!current.empty() && current.back() == '\r') {
                current.remove_suffix(1);
            }
            line_.clear();
            if (!processLine(current, on_event)) {
                return false;
            }
        }
        if (has_data_) {
            std::string data = std::move(data_);
            data_.clear();
            has_data_ = false;
            return on_event(data);
        }
        return true;
    }

private:
    bool processLine(std::string_view line, const std::function<bool(std::string_view)>& on_event) {
        if (line.empty()) {
            if (!has_data_) {
                return true;
            }
            std::string data = std::move(data_);
            data_.clear();
            has_data_ = false;
            return on_event(data);
        }
        if (line.front() == ':') {
            return true;
        }
        const std::size_t colon = line.find(':');
        const std::string_view field = colon == std::string_view::npos
                                           ? line
                                           : line.substr(0, colon);
        if (field != "data") {
            return true;
        }
        std::string_view value;
        if (colon != std::string_view::npos) {
            value = line.substr(colon + 1);
            if (!value.empty() && value.front() == ' ') {
                value.remove_prefix(1);
            }
        }
        if (has_data_) {
            data_.push_back('\n');
        }
        data_.append(value.data(), value.size());
        has_data_ = true;
        return true;
    }

    std::string line_;
    std::string data_;
    bool        has_data_ = false;
};

struct HttpCurlContext {
    std::size_t                           max_bytes = 0;
    std::chrono::steady_clock::time_point deadline{};
    CancellationToken                     cancel;
    nlohmann::json                        request_id;
    bool                                  has_request_id = false;
    bool                                  is_sse = false;
    bool                                  response_seen = false;
    bool                                  too_large = false;
    bool                                  cancelled = false;
    bool                                  timed_out = false;
    std::string                           body;
    std::string                           content_type;
    long                                  status = 0;
    std::string                           session_id;
    std::string                           protocol_version;
    SseParser                             parser;
};

std::size_t http_write_callback(char* data, std::size_t size, std::size_t count, void* user) {
    auto* context = static_cast<HttpCurlContext*>(user);
    const std::size_t total = size * count;
    if (total == 0) {
        return 0;
    }
    if (context->body.size() + total > context->max_bytes) {
        context->too_large = true;
        return 0;
    }
    context->body.append(data, total);
    if (!context->is_sse || !context->has_request_id) {
        return total;
    }
    const bool parsed = context->parser.feed(
        std::string_view(data, total), [&](std::string_view event_data) {
            try {
                const nlohmann::json message = nlohmann::json::parse(event_data);
                if (message.is_object() && message.contains("id") &&
                    message["id"] == context->request_id &&
                    (message.contains("result") || message.contains("error"))) {
                    context->response_seen = true;
                    return false;
                }
            } catch (const std::exception&) {
            }
            return true;
        });
    if (!parsed) {
        return 0;
    }
    return total;
}

std::size_t http_header_callback(char* data, std::size_t size, std::size_t count, void* user) {
    auto* context = static_cast<HttpCurlContext*>(user);
    const std::size_t total = size * count;
    const std::string_view line(data, total);
    if (line.rfind("HTTP/", 0) == 0) {
        const std::size_t space = line.find(' ');
        if (space != std::string_view::npos) {
            context->status = std::atol(std::string{line.substr(space + 1)}.c_str());
        }
        return total;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
        return total;
    }
    const std::string name = lower_copy(trim_copy(line.substr(0, colon)));
    const std::string value = trim_copy(line.substr(colon + 1));
    if (name == "content-type") {
        context->content_type = value;
        context->is_sse = lower_copy(value).rfind("text/event-stream", 0) == 0;
    } else if (name == "mcp-session-id") {
        context->session_id = value;
    } else if (name == "mcp-protocol-version") {
        context->protocol_version = value;
    }
    return total;
}

int http_progress_callback(void* user,
                           curl_off_t,
                           curl_off_t,
                           curl_off_t,
                           curl_off_t) {
    auto* context = static_cast<HttpCurlContext*>(user);
    if (context->cancel.cancelled()) {
        context->cancelled = true;
        return 1;
    }
    if (std::chrono::steady_clock::now() >= context->deadline) {
        context->timed_out = true;
        return 1;
    }
    return 0;
}

bool valid_header_name(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7f || c == ':') {
            return false;
        }
    }
    return true;
}

bool valid_header_value(std::string_view value) {
    for (const char c : value) {
        if (c == '\r' || c == '\n' || c == '\0') {
            return false;
        }
    }
    return true;
}

} // namespace

std::vector<std::pair<std::string, std::string>> resolve_mcp_env(
    const std::vector<std::string>& entries) {
    std::vector<std::pair<std::string, std::string>> resolved;
    resolved.reserve(entries.size());
    for (const std::string& entry : entries) {
        const std::size_t equals = entry.find('=');
        if (equals == std::string::npos || equals == 0) {
            throw McpError{McpErrorCode::ConfigInvalid, "malformed env entry"};
        }
        std::string key = entry.substr(0, equals);
        const std::string raw = entry.substr(equals + 1);
        std::string value;
        for (std::size_t index = 0; index < raw.size();) {
            if (raw[index] == '$' && index + 2 < raw.size() && raw[index + 1] == '$' &&
                raw[index + 2] == '{') {
                value += "${";
                index += 3;
            } else if (raw[index] == '$' && index + 1 < raw.size() && raw[index + 1] == '{') {
                const std::size_t close = raw.find('}', index + 2);
                if (close == std::string::npos) {
                    throw McpError{McpErrorCode::ConfigInvalid,
                                   "unterminated env reference"};
                }
                const std::string name = raw.substr(index + 2, close - (index + 2));
                const char* from_env = std::getenv(name.c_str());
                if (from_env == nullptr) {
                    throw McpError{McpErrorCode::ConfigInvalid,
                                   "missing environment variable: " + name};
                }
                value += from_env;
                index = close + 1;
            } else {
                value.push_back(raw[index]);
                ++index;
            }
        }
        resolved.emplace_back(std::move(key), std::move(value));
    }
    return resolved;
}

StdioMcpTransport::StdioMcpTransport(const McpServerConfig& config,
                                     McpConfig& mcp_config,
                                     ExecutionEnvironment& environment,
                                     Logger& logger)
    : config_(config),
      max_frame_bytes_(mcp_config.max_frame_bytes),
      log_child_stderr_(mcp_config.log_child_stderr),
      launch_dir_(mcp_config.launch_dir),
      environment_(environment),
      logger_(logger) {}

StdioMcpTransport::~StdioMcpTransport() {
    if (child_ != nullptr) {
        (void)close(std::chrono::milliseconds{200}).get();
    }
    closeCaptureFd();
}

bool StdioMcpTransport::openCaptureFd() {
    closeCaptureFd();
    captured_stderr_.clear();
    if (log_child_stderr_) {
        const std::filesystem::path directory = environment_.root() / ".ymh" / "mcp";
        const std::filesystem::path path =
            directory / (sanitize_server_id(config_.id.value) + ".stderr.log");
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND, 0600);
        if (fd < 0) {
            logger_.warn("mcp: cannot open child stderr log '" + path.string() +
                         "': " + std::strerror(errno));
            return false;
        }
        struct stat info {};
        capture_offset_ =
            ::fstat(fd, &info) == 0 ? static_cast<std::uintmax_t>(info.st_size) : 0;
        capture_path_ = path;
        capture_fd_ = fd;
        return true;
    }
    std::error_code temp_ec;
    const std::filesystem::path directory = std::filesystem::temp_directory_path(temp_ec);
    if (temp_ec) {
        logger_.warn("mcp: no temporary directory for a stderr capture: " +
                     temp_ec.message());
        return false;
    }
    int fd = -1;
#ifdef O_TMPFILE
    fd = ::open(directory.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
#endif
    if (fd < 0) {
        std::string tmpl = (directory / "ymh-mcp-XXXXXX").string();
        std::vector<char> buffer(tmpl.begin(), tmpl.end());
        buffer.push_back('\0');
        fd = ::mkstemp(buffer.data());
        if (fd >= 0) {
            capture_path_.clear();
            ::unlink(buffer.data());
        }
    }
    if (fd < 0) {
        logger_.warn("mcp: cannot create a stderr capture for '" + config_.id.value +
                     "': " + std::strerror(errno));
        return false;
    }
    capture_fd_ = fd;
    capture_offset_ = 0;
    capture_path_.clear();
    return true;
}

void StdioMcpTransport::closeCaptureFd() {
    if (capture_fd_ >= 0) {
        // Keep the last stderr tail available to failureContext() even though
        // the descriptor is about to disappear.
        captured_stderr_ = readCaptureTail();
        ::close(capture_fd_);
        capture_fd_ = -1;
    }
    capture_path_.clear();
    capture_offset_ = 0;
}

Task<void> StdioMcpTransport::start(CancellationToken cancel) {
    (void)cancel;
    if (child_ != nullptr) {
        return Task<void>{};
    }
    eof_ = false;
    close_notified_ = false;
    buffer_.clear();
    if (config_.transport != McpTransportKind::Stdio) {
        throw McpError{McpErrorCode::ConfigInvalid, "stdio transport requires stdio"};
    }
    if (config_.command.empty()) {
        throw McpError{McpErrorCode::ConfigInvalid, "stdio server has no command"};
    }

    ProcessRequest request;
    const std::string command = resolve_stdio_command(config_.command, launch_dir_);
    request.executable = command;
    request.argv.push_back(command);
    for (const std::string& argument : config_.args) {
        request.argv.push_back(argument);
    }
    request.environment = resolve_mcp_env(config_.env);
    request.env_mode = ProcessEnvMode::Inherit;
    request.capture_stdout = true;
    request.capture_stderr = false;

    try {
        request.cwd = config_.cwd.empty() ? environment_.root()
                                          : environment_.resolve(config_.cwd.string());
    } catch (const ToolError&) {
        throw McpError{McpErrorCode::ConfigInvalid,
                       "mcp server '" + config_.id.value +
                           "': cwd escapes the workspace root"};
    }

    if (openCaptureFd()) {
        if (log_child_stderr_) {
            request.stderr_path = capture_path_;
        } else {
            request.stderr_fd = capture_fd_;
        }
    }

    try {
        child_ = environment_.process().spawn(request).get();
    } catch (const ToolError& error) {
        throw McpError{McpErrorCode::SpawnFailed,
                       "spawn failed: " + command + ": " + error.what()};
    }
    if (child_ == nullptr) {
        throw McpError{McpErrorCode::SpawnFailed,
                       "spawn failed: " + command + ": spawn returned no child"};
    }
    return Task<void>{};
}

Task<void> StdioMcpTransport::send(const nlohmann::json& message,
                                   CancellationToken cancel) {
    if (child_ == nullptr) {
        throw McpError{McpErrorCode::TransportClosed, "transport is not started"};
    }
    std::string line = message.dump();
    if (line.size() > max_frame_bytes_) {
        throw McpError{McpErrorCode::ResultTooLarge, "outbound frame too large"};
    }
    line.push_back('\n');
    std::lock_guard<std::mutex> lock(send_mutex_);
    try {
        child_->writeStdin(line, cancel).get();
    } catch (const ToolError& error) {
        throw McpError{McpErrorCode::TransportClosed,
                       "transport write failed: " + std::string{error.what()}};
    }
    return Task<void>{};
}

void StdioMcpTransport::setMessageHandler(std::function<void(nlohmann::json)> handler) {
    message_handler_ = std::move(handler);
}

void StdioMcpTransport::setCloseHandler(
    std::function<void(McpDisconnectReason)> handler) {
    close_handler_ = std::move(handler);
}

Task<void> StdioMcpTransport::close(std::chrono::milliseconds grace) {
    if (child_ == nullptr) {
        return Task<void>{};
    }
    child_->closeStdin();
    if (!child_->reaped() && !child_->tryReap().has_value()) {
        child_->signal(SIGTERM);
        const auto deadline = std::chrono::steady_clock::now() + grace;
        while (!child_->reaped() && std::chrono::steady_clock::now() < deadline) {
            if (child_->tryReap().has_value()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        if (!child_->reaped()) {
            child_->signal(SIGKILL);
        }
    }
    child_.reset();
    closeCaptureFd();
    return Task<void>{};
}

std::string StdioMcpTransport::readCaptureTail() const {
    if (capture_fd_ < 0) {
        return captured_stderr_;
    }
    struct stat info {};
    if (::fstat(capture_fd_, &info) != 0) {
        return captured_stderr_;
    }
    constexpr std::uintmax_t kMaxCaptureScan = 64u * 1024u;
    const auto               size            = static_cast<std::uintmax_t>(info.st_size);
    std::uintmax_t           begin           = capture_offset_;
    if (size > begin + kMaxCaptureScan) {
        begin = size - kMaxCaptureScan;
    }
    if (begin >= size) {
        return captured_stderr_;
    }
    std::string raw(static_cast<std::size_t>(size - begin), '\0');
    const ssize_t count =
        ::pread(capture_fd_, raw.data(), raw.size(), static_cast<off_t>(begin));
    if (count <= 0) {
        return captured_stderr_;
    }
    raw.resize(static_cast<std::size_t>(count));
    return raw;
}

std::string StdioMcpTransport::failureContext() {
    std::string context;
    if (child_ != nullptr && !child_->reaped()) {
        if (const std::optional<ProcessResult> status = child_->tryReap();
            status.has_value()) {
            if (status->signalled) {
                context = "server killed by signal " + std::to_string(status->signal);
            } else {
                context = "server exited with code " + std::to_string(status->exit_code);
            }
        }
    }
    const std::string stderr_tail = readCaptureTail();
    if (!stderr_tail.empty()) {
        if (!context.empty()) {
            context.push_back('\n');
        }
        context += stderr_tail;
    }
    if (captured_stderr_.empty() && !stderr_tail.empty()) {
        captured_stderr_ = stderr_tail;
    }
    return bound_mcp_reason(context);
}

std::uint64_t StdioMcpTransport::childPid() const noexcept {
    return child_ == nullptr ? 0 : child_->pid();
}

bool StdioMcpTransport::poll(std::chrono::milliseconds timeout) {
    if (child_ == nullptr || eof_) {
        return false;
    }
    const int fd = childStdoutFd(*child_);
    if (fd < 0) {
        return false;
    }
    pollfd descriptor{fd, POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
    if (ready == 0) {
        return false;
    }
    if (ready < 0) {
        if (errno == EINTR) {
            return false;
        }
        notifyClose(McpDisconnectReason::TransportError);
        return false;
    }

    std::array<char, 8192> chunk{};
    std::size_t count = 0;
    try {
        count = child_->readStdout(std::span<char>(chunk.data(), chunk.size()), {}).get();
    } catch (const CancellationError&) {
        return false;
    } catch (const ToolError&) {
        notifyClose(McpDisconnectReason::TransportError);
        return false;
    }
    if (count == 0) {
        eof_ = true;
        notifyClose(McpDisconnectReason::ServerEof);
        return false;
    }
    buffer_.append(chunk.data(), count);
    if (buffer_.size() > max_frame_bytes_) {
        notifyClose(McpDisconnectReason::ProtocolError);
        return false;
    }

    std::size_t newline = std::string::npos;
    while ((newline = buffer_.find('\n')) != std::string::npos) {
        std::string line = buffer_.substr(0, newline);
        buffer_.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            dispatchLine(std::move(line));
        }
    }
    return true;
}

void StdioMcpTransport::dispatchLine(std::string line) {
    nlohmann::json message;
    try {
        message = nlohmann::json::parse(line);
    } catch (const std::exception&) {
        logger_.warn("mcp: dropping malformed frame");
        return;
    }
    if (message_handler_) {
        message_handler_(std::move(message));
    }
}

void StdioMcpTransport::notifyClose(McpDisconnectReason reason) {
    if (close_notified_) {
        return;
    }
    close_notified_ = true;
    if (close_handler_) {
        close_handler_(reason);
    }
}

HttpSseMcpTransport::HttpSseMcpTransport(const McpServerConfig& config,
                                         McpConfig& mcp_config,
                                         Logger& logger)
    : config_(config),
      max_frame_bytes_(mcp_config.max_frame_bytes),
      handshake_timeout_(mcp_config.handshake_timeout),
      list_timeout_(mcp_config.list_timeout),
      logger_(logger) {}

HttpSseMcpTransport::~HttpSseMcpTransport() = default;

Task<void> HttpSseMcpTransport::start(CancellationToken cancel) {
    (void)cancel;
    if (config_.transport != McpTransportKind::HttpSse) {
        throw McpError{McpErrorCode::ConfigInvalid, "http_sse transport requires http_sse"};
    }
    if (config_.url.empty()) {
        throw McpError{McpErrorCode::ConfigInvalid, "http_sse server has no url"};
    }
    if (config_.url.rfind("http://", 0) != 0 && config_.url.rfind("https://", 0) != 0) {
        throw McpError{McpErrorCode::ConfigInvalid,
                       "http_sse server url must start with http:// or https://"};
    }
    std::vector<std::pair<std::string, std::string>> headers =
        resolve_mcp_env(config_.header_env);
    for (const auto& [name, value] : headers) {
        if (!valid_header_name(name) || !valid_header_value(value)) {
            throw McpError{McpErrorCode::ConfigInvalid, "malformed http header"};
        }
    }
    {
        const std::lock_guard lock(state_mutex_);
        headers_ = std::move(headers);
        session_id_.clear();
        protocol_version_.clear();
        close_notified_ = false;
        started_ = true;
    }
    return Task<void>{};
}

void HttpSseMcpTransport::setMessageHandler(std::function<void(nlohmann::json)> handler) {
    message_handler_ = std::move(handler);
}

void HttpSseMcpTransport::setCloseHandler(
    std::function<void(McpDisconnectReason)> handler) {
    close_handler_ = std::move(handler);
}

Task<void> HttpSseMcpTransport::close(std::chrono::milliseconds grace) {
    (void)grace;
    const std::lock_guard lock(state_mutex_);
    started_ = false;
    session_id_.clear();
    protocol_version_.clear();
    headers_.clear();
    return Task<void>{};
}

std::uint64_t HttpSseMcpTransport::childPid() const noexcept { return 0; }

void HttpSseMcpTransport::notifyClose(McpDisconnectReason reason) {
    std::function<void(McpDisconnectReason)> handler;
    {
        const std::lock_guard lock(state_mutex_);
        if (close_notified_) {
            return;
        }
        close_notified_ = true;
        handler = close_handler_;
    }
    if (handler) {
        handler(reason);
    }
}

void HttpSseMcpTransport::dispatchJsonMessage(nlohmann::json message) {
    if (!message.is_object()) {
        logger_.warn("mcp: dropping non-object frame");
        return;
    }
    if (message.contains("result") && message["result"].is_object()) {
        const nlohmann::json& result = message["result"];
        if (result.contains("protocolVersion") && result["protocolVersion"].is_string()) {
            const std::lock_guard lock(state_mutex_);
            protocol_version_ = result["protocolVersion"].get<std::string>();
        }
    }
    if (message_handler_) {
        message_handler_(std::move(message));
    }
}

bool HttpSseMcpTransport::dispatchBody(const std::string& body,
                                       const std::string& content_type) {
    bool dispatched = false;
    const auto dispatch_one = [&](std::string_view data) {
        try {
            nlohmann::json parsed = nlohmann::json::parse(data);
            if (parsed.is_array()) {
                for (auto& entry : parsed) {
                    if (entry.is_object()) {
                        dispatchJsonMessage(std::move(entry));
                        dispatched = true;
                    }
                }
            } else if (parsed.is_object()) {
                dispatchJsonMessage(std::move(parsed));
                dispatched = true;
            }
        } catch (const std::exception&) {
            logger_.warn("mcp: dropping malformed http frame");
        }
        return true;
    };

    const std::string lowered_type = lower_copy(content_type);
    const bool is_sse = lowered_type.rfind("text/event-stream", 0) == 0 ||
                        (lowered_type.find("json") == std::string::npos &&
                         (body.rfind("data:", 0) == 0 || body.rfind("event:", 0) == 0 ||
                          body.find("\ndata:") != std::string::npos));
    if (is_sse) {
        SseParser parser;
        (void)parser.feed(body, dispatch_one);
        (void)parser.finish(dispatch_one);
    } else {
        (void)dispatch_one(body);
    }
    return dispatched;
}

Task<void> HttpSseMcpTransport::send(const nlohmann::json& message,
                                     CancellationToken cancel) {
    std::chrono::milliseconds timeout = config_.call_timeout;
    const std::string method =
        message.is_object() ? message.value("method", std::string{}) : std::string{};
    if (method == "initialize") {
        timeout = handshake_timeout_;
    } else if (method == "tools/list" || method == "ping") {
        timeout = list_timeout_;
    } else if (!message.is_object() || !message.contains("id") || message["id"].is_null()) {
        timeout = handshake_timeout_;
    }
    return sendWithTimeout(message, timeout, cancel);
}

Task<void> HttpSseMcpTransport::sendWithTimeout(const nlohmann::json& message,
                                                std::chrono::milliseconds timeout,
                                                CancellationToken cancel) {
    {
        const std::lock_guard lock(state_mutex_);
        if (!started_) {
            throw McpError{McpErrorCode::TransportClosed, "transport is not started"};
        }
    }
    const std::string body = message.dump();
    if (body.size() > max_frame_bytes_) {
        throw McpError{McpErrorCode::ResultTooLarge, "outbound frame too large"};
    }
    const bool is_request = message.is_object() && message.contains("id") &&
                            !message["id"].is_null() && message.contains("method");
    if (timeout.count() <= 0) {
        timeout = std::chrono::milliseconds{60'000};
    }

    std::string session_id;
    std::string protocol_version;
    std::vector<std::pair<std::string, std::string>> configured;
    {
        const std::lock_guard lock(state_mutex_);
        configured = headers_;
        session_id = session_id_;
        protocol_version = protocol_version_;
    }
    bool has_explicit_authorization = false;
    for (const auto& [name, value] : configured) {
        (void)value;
        if (lower_copy(name) == "authorization") {
            has_explicit_authorization = true;
        }
    }

    std::string oauth_token;
    std::string oauth_error;
    if (!has_explicit_authorization) {
        const std::lock_guard oauth_lock(oauth_mutex_);
        const std::optional<std::string> token =
            mcp_oauth_ensure_access_token(config_, oauth_store_, &oauth_error);
        if (token.has_value()) {
            oauth_token = *token;
        }
    }

    const auto build_headers = [&](const std::string& token) {
        std::vector<std::pair<std::string, std::string>> headers;
        std::vector<std::string> present;
        const auto add_header = [&](const std::string& name, const std::string& value) {
            const std::string lowered = lower_copy(name);
            for (const std::string& existing : present) {
                if (existing == lowered) {
                    return;
                }
            }
            present.push_back(lowered);
            headers.emplace_back(name, value);
        };
        for (const auto& [name, value] : configured) {
            add_header(name, value);
        }
        add_header("Content-Type", "application/json");
        add_header("Accept", "application/json, text/event-stream");
        if (!session_id.empty()) {
            add_header("Mcp-Session-Id", session_id);
        }
        if (!protocol_version.empty()) {
            add_header("MCP-Protocol-Version", protocol_version);
        }
        if (!has_explicit_authorization && !token.empty()) {
            add_header("Authorization", "Bearer " + token);
        }
        return headers;
    };

    RequestOptions options;
    options.timeout = timeout;
    options.expect_response = is_request;
    const nlohmann::json* request_id = is_request ? &message["id"] : nullptr;
    long status = postMessage(build_headers(oauth_token), body, request_id, options, cancel,
                              !has_explicit_authorization);
    if (!has_explicit_authorization && (status == 401 || status == 403)) {
        bool refreshed = false;
        if (status == 401 && !oauth_token.empty()) {
            const std::lock_guard oauth_lock(oauth_mutex_);
            std::string new_token;
            std::string refresh_error;
            refreshed = mcp_oauth_refresh_access_token(config_, oauth_store_, &refresh_error,
                                                       &new_token);
            if (refreshed) {
                oauth_token = std::move(new_token);
                oauth_error.clear();
            } else {
                oauth_error = "oauth token refresh failed: " + refresh_error +
                              "; run `ymh mcp login " + config_.id.value + "`";
            }
        }
        if (refreshed) {
            status = postMessage(build_headers(oauth_token), body, request_id, options, cancel,
                                 true);
        }
        if (status == 401 || status == 403) {
            notifyClose(McpDisconnectReason::TransportError);
            std::string reason =
                "http transport returned status " + std::to_string(status) +
                " (authentication required";
            if (!oauth_error.empty()) {
                reason += ": " + oauth_error;
            } else {
                reason += "; run `ymh mcp login " + config_.id.value + "`";
            }
            reason += ")";
            throw McpError{McpErrorCode::TransportClosed, std::move(reason)};
        }
    }
    return Task<void>{};
}

long HttpSseMcpTransport::postMessage(
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body,
    const nlohmann::json* request_id,
    const RequestOptions& options,
    CancellationToken cancel,
    bool allow_auth_status) {
    ensure_curl_global_init();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        throw McpError{McpErrorCode::TransportClosed, "http transport initialization failed"};
    }
    HttpCurlContext context;
    context.max_bytes = max_frame_bytes_;
    context.cancel = cancel;
    context.deadline = std::chrono::steady_clock::now() + options.timeout;
    if (request_id != nullptr) {
        context.request_id = *request_id;
        context.has_request_id = true;
    }

    curl_slist* header_list = nullptr;
    for (const auto& [name, value] : headers) {
        const std::string line = name + ": " + value;
        header_list = curl_slist_append(header_list, line.c_str());
    }
    // Disable libcurl's automatic Expect: 100-continue probe; small MCP servers
    // often do not implement interim responses.
    header_list = curl_slist_append(header_list, "Expect:");

    const std::int64_t clamped_ms =
        std::clamp(static_cast<std::int64_t>(options.timeout.count()), std::int64_t{1},
                   std::int64_t{3'600'000});
    const long timeout_ms = static_cast<long>(clamped_ms);
    const long connect_ms = std::min(timeout_ms, 15'000L);
    curl_easy_setopt(curl, CURLOPT_URL, config_.url.c_str());
    // MCP Streamable HTTP works over HTTP/1.1; pinning it avoids spurious ALPN
    // HTTP/2 negotiation failures from internal TLS terminators.
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    char curl_error_buffer[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error_buffer);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &context);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, http_header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &context);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, http_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &context);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_ms);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 0L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    const CURLcode result = curl_easy_perform(curl);
    long                status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    context.status = status;
    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);

    {
        const std::lock_guard lock(state_mutex_);
        if (!context.session_id.empty()) {
            session_id_ = context.session_id;
        }
        if (!context.protocol_version.empty()) {
            protocol_version_ = context.protocol_version;
        }
    }

    if (context.too_large) {
        throw McpError{McpErrorCode::ResultTooLarge, "http response too large"};
    }
    if (context.cancelled && cancel.cancelled()) {
        throw McpError{McpErrorCode::Cancelled, "request cancelled"};
    }
    if (context.timed_out || result == CURLE_OPERATION_TIMEDOUT) {
        throw McpError{McpErrorCode::CallTimeout, "http request timed out"};
    }
    const bool stopped_after_response = context.response_seen && result == CURLE_WRITE_ERROR;
    if (result != CURLE_OK && !stopped_after_response) {
        notifyClose(McpDisconnectReason::TransportError);
        std::string reason =
            std::string{"http transport failed: "} + curl_easy_strerror(result);
        const std::string detail = curl_error_buffer[0] != '\0'
                                       ? std::string{curl_error_buffer}
                                       : std::string{};
        if (!detail.empty()) {
            reason += " (" + detail + ")";
        }
        throw McpError{McpErrorCode::TransportClosed, std::move(reason)};
    }
    if (allow_auth_status && (context.status == 401 || context.status == 403)) {
        return context.status;
    }
    if (context.status < 200 || context.status >= 300) {
        if (context.status == 404) {
            const std::lock_guard lock(state_mutex_);
            session_id_.clear();
        }
        notifyClose(McpDisconnectReason::TransportError);
        std::string reason = "http transport returned status " + std::to_string(context.status);
        if (context.status == 404) {
            reason += " (session expired)";
        }
        throw McpError{McpErrorCode::TransportClosed, std::move(reason)};
    }
    if (context.body.empty()) {
        if (options.expect_response) {
            throw McpError{McpErrorCode::ProtocolViolation, "http response contained no message"};
        }
        return context.status;
    }
    const bool dispatched = dispatchBody(context.body, context.content_type);
    if (!dispatched && options.expect_response) {
        throw McpError{McpErrorCode::ProtocolViolation, "http response contained no json-rpc message"};
    }
    return context.status;
}

} // namespace ymh
