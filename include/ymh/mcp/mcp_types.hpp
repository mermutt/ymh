#pragma once

// MCP adapter types, configuration, and error taxonomy (15-mcp-adapter.md §2,
// §4.1). This header pins the provider-visible identities, the lifecycle state
// machine, the wire error vocabulary, and the `[mcp]` bounds. It depends only on
// core/session/execution/policy; it never includes a UI or transport type (M16).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "ymh/core/event.hpp"
#include "ymh/execution/errors.hpp"
#include "ymh/policy/permission_policy.hpp"

namespace ymh {

struct McpServerId {
    std::string value;
    auto operator<=>(const McpServerId&) const = default;
};

struct McpRemoteToolName {
    std::string value;
    auto operator<=>(const McpRemoteToolName&) const = default;
};

struct McpRequestId {
    std::int64_t value{0};
    auto operator<=>(const McpRequestId&) const = default;
};

enum class McpServerState : std::uint8_t {
    Disabled,
    Starting,
    Ready,
    Degraded,
    Disconnected,
    Failed,
    Stopped,
};

enum class McpTransportKind : std::uint8_t {
    Stdio,
    HttpSse,
};

[[nodiscard]] std::string_view mcp_state_token(McpServerState state) noexcept;
[[nodiscard]] std::optional<McpServerState> parse_mcp_state(std::string_view name) noexcept;
[[nodiscard]] std::string_view mcp_transport_token(McpTransportKind kind) noexcept;
[[nodiscard]] std::optional<McpTransportKind> parse_mcp_transport(std::string_view name) noexcept;

// `[a-z][a-z0-9_]{0,31}` (07 §2.1 ToolName sub-segment grammar, M3).
[[nodiscard]] bool is_valid_mcp_server_id(std::string_view value) noexcept;

// 25-D13: deterministic normalization of a localcode server name to a valid ymh
// id. Header-visible because `config.cpp` (`apply_mcp_servers_object`) calls it
// from a different TU. Algorithm (pinned):
//   lower = lowercase(name)
//   replace '-', '.', ' ' with '_'; drop every other char
//   if empty or first char not [a-z]: prefix "s"
//   truncate to 32
//   if still empty: "server"
[[nodiscard]] std::string normalize_mcp_server_id(std::string_view name);

// 25-D13: bound on the terminating id-dedupe loop (M2/N9). Header-visible for
// the same cross-TU reason as `normalize_mcp_server_id`.
inline constexpr std::size_t kMaxMcpDedupeAttempts = 10000;

enum class McpErrorCode : std::uint8_t {
    ConfigInvalid,
    SpawnFailed,
    TransportClosed,
    HandshakeTimeout,
    HandshakeRejected,
    ProtocolViolation,
    SchemaIncompatible,
    UnknownTool,
    CallTimeout,
    ServerError,
    RpcError,
    ResultTooLarge,
    Cancelled,
    CapExhausted,
    Internal,
};

[[nodiscard]] std::string_view to_string(McpErrorCode code) noexcept;

// 70-D7/70-D11: UTF-8-safe truncation. Returns a prefix of `text` of at most
// `max_bytes` bytes, never splitting a UTF-8 codepoint; an invalid byte counts as
// one byte. Callers: bound_mcp_reason (mcp_types.cpp) and mcp_status_detail
// (host_runtime.cpp). Total; never throws.
[[nodiscard]] std::string mcp_truncate_utf8(std::string_view text, std::size_t max_bytes);

// 70-D7: the single bound/redact choke point for an MCP failure reason. Coerces to
// valid UTF-8, strips control bytes, drops secret-shaped lines (69-D6 marker set),
// and bounds to <=4 non-empty lines / <=512 bytes / <=240 bytes per line while
// preserving newlines. Total and idempotent; never throws. Callers: McpManager's
// failure sites (src/mcp/mcp_manager.cpp).
[[nodiscard]] std::string bound_mcp_reason(std::string_view reason);

// 15 §2.2: the single classification boundary. Maps an adapter failure onto the
// frozen `07 §2.1` vocabulary so no MCP-specific code reaches a durable result.
[[nodiscard]] ToolErrorCode to_tool_error_code(McpErrorCode code) noexcept;

class McpError final : public std::runtime_error {
public:
    McpError(McpErrorCode code, std::string message);
    [[nodiscard]] McpErrorCode code() const noexcept { return code_; }

private:
    McpErrorCode code_;
};

enum class McpDisconnectReason : std::uint8_t {
    ClientClose,
    ServerEof,
    SpawnFailed,
    ProtocolError,
    TransportError,
};

// 70-D5: the total disconnect-reason token map. Never returns a bare
// McpDisconnectReason spelling; used by DefaultMcpClient's transport-closed
// reason. Mirrors mcp_state_token.
[[nodiscard]] std::string_view mcp_disconnect_token(McpDisconnectReason reason) noexcept;

struct McpToolInfo {
    McpRemoteToolName          remote_name;
    std::string                description;
    nlohmann::json             input_schema;
    bool                       destructive{false};
    std::optional<std::string> title;
};

struct McpResourceInfo {
    std::string uri;
    std::string name;
    std::string description;
    std::string mime_type;
};

struct McpResourceContent {
    std::string uri;
    std::string mime_type;
    std::string text;
    bool        has_text{false};
    std::size_t blob_bytes{0};
};

struct McpResourceReadResult {
    std::vector<McpResourceContent> contents;
};

struct McpCallResult {
    nlohmann::json                content;
    bool                          is_error{false};
    std::optional<nlohmann::json> structured_content;
};

struct McpCallOptions {
    ToolCallId                call_id;
    std::chrono::milliseconds timeout{0};
    std::size_t               max_bytes{0};
    // 46-D8: the remaining per-tool-run budget. `nullopt` => no tool deadline;
    // `0ms` => already expired (immediate CallTimeout); `>0` => a ceiling the
    // client combines with the configured server timeout via min().
    std::optional<std::chrono::milliseconds> deadline;
};

struct McpServerStatus {
    McpServerId              id;
    McpServerState           state{McpServerState::Disabled};
    std::string              server_name;
    std::string              server_version;
    std::string              protocol_version;
    std::size_t              tool_count{0};
    std::vector<std::string> skipped_tools;
    std::string              last_error;
};

struct McpOAuthConfig {
    bool        enabled{false};
    std::string client_id;
    std::string client_secret;
    std::string client_secret_env;
    std::uint16_t callback_port{0};
    std::string auth_server_metadata_url;
    std::string scopes;
};

struct McpServerConfig {
    McpServerId              id;

    bool                     enabled{true};
    bool                     required{false};

    McpTransportKind         transport{McpTransportKind::Stdio};

    std::string              command;
    std::vector<std::string> args;
    std::vector<std::string> env;
    std::filesystem::path    cwd;

    std::string              url;
    std::vector<std::string> header_env;
    McpOAuthConfig           oauth;

    std::string              protocol_version;

    std::vector<std::string> allowed_tools;
    std::vector<std::string> denied_tools;

    // 93-MD1: declaration only; McpManager does not read this field. The
    // effective value is the global-layer server settings lowered by the
    // daemon into PermissionConfig::tool_defaults (15 AM-3).
    PolicyVerdict            default_verdict{PolicyVerdict::Allow};
    std::chrono::milliseconds call_timeout{60'000};
    std::size_t              max_result_bytes{1u * 1024u * 1024u};
};

struct McpConfig {
    bool                         enabled{true};

    std::vector<McpServerConfig> servers;

    std::size_t                  max_servers{8};
    std::size_t                  max_inflight_calls_per_server{4};

    std::chrono::milliseconds    startup_deadline{5'000};
    std::chrono::milliseconds    handshake_timeout{10'000};
    std::chrono::milliseconds    list_timeout{5'000};
    std::size_t                  list_max_pages{64};

    std::uint32_t                reconnect_max_attempts{5};
    std::chrono::milliseconds    reconnect_initial_backoff{500};
    std::chrono::milliseconds    reconnect_max_backoff{30'000};
    double                       reconnect_jitter{0.25};
    std::chrono::milliseconds    reconnect_stable_window{30'000};
    std::chrono::milliseconds    ping_interval{15'000};

    std::chrono::milliseconds    shutdown_grace{2'000};

    std::size_t                  max_frame_bytes{8u * 1024u * 1024u};

    bool                         allow_network_servers{false};

    // 50-D3.5: capture each stdio child's raw stderr to a per-server 0600 file
    // under <workspace>/.ymh/mcp/. Off by default; global-layer only.
    bool                         log_child_stderr{false};

    // 73-D3: the directory the daemon was launched from (the supervisor's
    // invocation cwd). A stdio server's relative `command` is resolved against
    // it, so a relative interpreter/venv path behaves as it would in the user's
    // shell instead of against the child's cwd. Empty => no resolution.
    std::filesystem::path        launch_dir;
};

namespace payload {

struct McpServerStatusChanged {
    McpServerId     server;
    McpServerState  state;
    std::size_t     tool_count{0};
    std::string     reason;
};

void to_json(nlohmann::json& json, const McpServerStatusChanged& status);
void from_json(const nlohmann::json& json, McpServerStatusChanged& status);

} // namespace payload

template <>
struct EventTraits<payload::McpServerStatusChanged> {
    static constexpr EventType type = EventType::McpServerStatusChanged;
};

} // namespace ymh
