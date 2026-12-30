#pragma once

// MCP transport seam plus the stdio and Streamable HTTP implementations
// (15-mcp-adapter.md §4.2, §5.1). One transport at a time per client; a
// reconnect replaces the transport inside the same client (§5.4). Stdio framing
// is newline-delimited JSON, not 05's length-prefixed codec (§2.3).

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "ymh/core/cancellation.hpp"
#include "ymh/core/logger.hpp"
#include "ymh/core/task.hpp"
#include "ymh/execution/environment.hpp"
#include "ymh/execution/process.hpp"
#include "ymh/mcp/mcp_oauth.hpp"
#include "ymh/mcp/mcp_types.hpp"

namespace ymh {

class McpTransport {
public:
    virtual ~McpTransport() = default;

    virtual Task<void> start(CancellationToken) = 0;

    virtual Task<void> send(const nlohmann::json& message, CancellationToken) = 0;

    virtual void setMessageHandler(std::function<void(nlohmann::json)>) = 0;
    virtual void setCloseHandler(std::function<void(McpDisconnectReason)>) = 0;

    virtual Task<void> close(std::chrono::milliseconds grace) = 0;

    virtual std::uint64_t childPid() const noexcept = 0;
};

// Additive implementation seam (not part of the pinned 15 §4.2 interface): a
// synchronous poll hook, so a client can bound a read with a deadline on the
// eager `Task` model this codebase materializes. A transport that does not
// implement it is expected to dispatch responses during `send` (the scripted
// test transport).
class McpPollableTransport {
public:
    virtual ~McpPollableTransport() = default;

    // Wait up to `timeout` for at least one inbound frame, dispatching handlers.
    // Returns false on timeout or EOF. Never blocks past the timeout.
    virtual bool poll(std::chrono::milliseconds timeout) = 0;
};

// 70-A2: additive diagnostic seam. `failureContext()` returns the bounded, redacted
// context of the most recent failure (child exit status when known + a bounded tail
// of the child's captured stderr). Empty when unavailable; never secret-bearing;
// never throws. A transport without the seam yields no context.
class McpDiagnosticTransport {
public:
    virtual ~McpDiagnosticTransport() = default;

    [[nodiscard]] virtual std::string failureContext() = 0;
};

// Additive seam for transports that bound one request synchronously: the client
// supplies the exact remaining request deadline instead of the transport
// guessing from the method name.
class McpTimedTransport {
public:
    virtual ~McpTimedTransport() = default;

    virtual Task<void> sendWithTimeout(const nlohmann::json& message,
                                       std::chrono::milliseconds timeout,
                                       CancellationToken cancel) = 0;
};

// Resolve "KEY=VALUE" entries; each VALUE may contain ${ENV} references read
// from the process environment. Throws McpError{ConfigInvalid} when a variable
// is missing or an entry is malformed. Resolved values are never logged (M12).
[[nodiscard]] std::vector<std::pair<std::string, std::string>> resolve_mcp_env(
    const std::vector<std::string>& entries);

class StdioMcpTransport final : public McpTransport,
                                public McpPollableTransport,
                                public McpDiagnosticTransport {
public:
    StdioMcpTransport(const McpServerConfig& config,
                      McpConfig& mcp_config,
                      ExecutionEnvironment& environment,
                      Logger& logger);
    ~StdioMcpTransport() override;

    StdioMcpTransport(const StdioMcpTransport&) = delete;
    StdioMcpTransport& operator=(const StdioMcpTransport&) = delete;

    Task<void> start(CancellationToken cancel) override;
    Task<void> send(const nlohmann::json& message, CancellationToken cancel) override;
    void setMessageHandler(std::function<void(nlohmann::json)> handler) override;
    void setCloseHandler(std::function<void(McpDisconnectReason)> handler) override;
    Task<void> close(std::chrono::milliseconds grace) override;
    std::uint64_t childPid() const noexcept override;

    bool poll(std::chrono::milliseconds timeout) override;

    [[nodiscard]] std::string failureContext() override;

private:
    void dispatchLine(std::string line);
    void notifyClose(McpDisconnectReason reason);
    void closeCaptureFd();
    bool openCaptureFd();
    [[nodiscard]] std::string readCaptureTail() const;

    McpServerConfig                     config_;
    std::size_t                         max_frame_bytes_;
    bool                                log_child_stderr_;
    std::filesystem::path               launch_dir_;
    ExecutionEnvironment&               environment_;
    Logger&                             logger_;
    std::unique_ptr<ChildProcessHandle> child_;
    std::function<void(nlohmann::json)> message_handler_;
    std::function<void(McpDisconnectReason)> close_handler_;
    std::mutex                          send_mutex_;
    std::string                         buffer_;
    std::filesystem::path               capture_path_;
    int                                 capture_fd_{-1};
    std::uintmax_t                      capture_offset_{0};
    std::string                         captured_stderr_;
    bool                                eof_ = false;
    bool                                close_notified_ = false;
};

// Remote MCP endpoint using Streamable HTTP: JSON-RPC messages are POSTed to
// the server URL and responses arrive as application/json or as an
// text/event-stream event stream. The Mcp-Session-Id returned by initialize is
// echoed on subsequent requests. Configured `header_env` entries are resolved
// at start and sent with every request; resolved values are never logged.
class HttpSseMcpTransport final : public McpTransport,
                                  public McpTimedTransport {
public:
    HttpSseMcpTransport(const McpServerConfig& config,
                        McpConfig& mcp_config,
                        Logger& logger);
    ~HttpSseMcpTransport() override;

    HttpSseMcpTransport(const HttpSseMcpTransport&) = delete;
    HttpSseMcpTransport& operator=(const HttpSseMcpTransport&) = delete;

    Task<void> start(CancellationToken cancel) override;
    Task<void> send(const nlohmann::json& message, CancellationToken cancel) override;
    Task<void> sendWithTimeout(const nlohmann::json& message,
                               std::chrono::milliseconds timeout,
                               CancellationToken cancel) override;
    void setMessageHandler(std::function<void(nlohmann::json)> handler) override;
    void setCloseHandler(std::function<void(McpDisconnectReason)> handler) override;
    Task<void> close(std::chrono::milliseconds grace) override;
    std::uint64_t childPid() const noexcept override;

private:
    struct RequestOptions {
        std::chrono::milliseconds timeout{60'000};
        bool                      expect_response{false};
    };

    long postMessage(const std::vector<std::pair<std::string, std::string>>& headers,
                     const std::string& body,
                     const nlohmann::json* request_id,
                     const RequestOptions& options,
                     CancellationToken cancel,
                     bool allow_auth_status);
    void dispatchJsonMessage(nlohmann::json message);
    bool dispatchBody(const std::string& body, const std::string& content_type);
    void notifyClose(McpDisconnectReason reason);

    McpServerConfig                    config_;
    std::size_t                        max_frame_bytes_;
    std::chrono::milliseconds          handshake_timeout_;
    std::chrono::milliseconds          list_timeout_;
    Logger&                            logger_;
    std::function<void(nlohmann::json)> message_handler_;
    std::function<void(McpDisconnectReason)> close_handler_;
    std::mutex                         state_mutex_;
    std::mutex                         oauth_mutex_;
    McpOAuthStore                      oauth_store_;
    std::vector<std::pair<std::string, std::string>> headers_;
    std::string                        session_id_;
    std::string                        protocol_version_;
    bool                               started_ = false;
    bool                               close_notified_ = false;
};

} // namespace ymh
