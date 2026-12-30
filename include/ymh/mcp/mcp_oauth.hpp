#pragma once

// OAuth 2.1 client support for remote MCP servers. Implements the MCP
// authorization discovery chain (RFC 9728 protected-resource metadata and
// RFC 8414 / OpenID authorization-server metadata), optional dynamic client
// registration, PKCE authorization-code login with a localhost callback, token
// storage, and refresh-token rotation. Tokens and client secrets are stored in
// a 0600 credentials file, never in the config document or logs.

#include <chrono>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

#include "ymh/mcp/mcp_types.hpp"

namespace ymh {

struct McpOAuthTokens {
    std::string                            access_token;
    std::string                            refresh_token;
    std::string                            token_type{"Bearer"};
    std::string                            scope;
    std::chrono::system_clock::time_point  expires_at{};
};

struct McpOAuthCredentials {
    std::string    server_url;
    std::string    resource;
    std::string    issuer;
    std::string    client_id;
    std::string    client_secret;
    std::string    authorization_endpoint;
    std::string    token_endpoint;
    std::string    registration_endpoint;
    std::string    redirect_uri;
    std::string    token_endpoint_auth_method;
    std::string    scope;
    McpOAuthTokens tokens;
};

// `$YMH_MCP_OAUTH_STORE`, else `$XDG_CONFIG_HOME/ymh/mcp-oauth.json`, else
// `$HOME/.config/ymh/mcp-oauth.json`.
[[nodiscard]] std::filesystem::path default_mcp_oauth_store_path();

class McpOAuthStore {
public:
    explicit McpOAuthStore(std::filesystem::path path = default_mcp_oauth_store_path());

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::optional<McpOAuthCredentials> load(std::string_view server_id) const;
    bool save(std::string_view server_id, const McpOAuthCredentials& credentials,
              std::string* error = nullptr) const;
    bool remove(std::string_view server_id, std::string* error = nullptr) const;

private:
    std::filesystem::path path_;
};

struct McpOAuthLoginOptions {
    std::string                  server_id;
    std::string                  server_url;
    McpOAuthConfig               oauth;
    bool                         no_browser{false};
    std::istream*                in{nullptr};
    std::ostream*                out{nullptr};
    std::ostream*                err{nullptr};
    // Optional hook (tests / custom frontends): invoked with the authorization
    // URL instead of printing/opening a browser. The flow does not return from
    // this callback until it returns; the local callback listener is already
    // accepting connections.
    std::function<void(const std::string& url)> on_authorization_url;
    std::chrono::seconds                        callback_timeout{300};
};

// Runs discovery + registration (when no clientId is configured) + PKCE login,
// exchanges the code, saves the resulting credentials to the default store,
// and returns them. Throws McpError on failure.
[[nodiscard]] McpOAuthCredentials mcp_oauth_login(const McpOAuthLoginOptions& options);

// Removes saved OAuth credentials for `server_id`.
bool mcp_oauth_logout(std::string_view server_id, std::string* error = nullptr);

// Returns a currently usable access token for `server`, refreshing an expired
// one through the stored refresh token when possible. Returns nullopt with
// `error` set when authentication is required or refresh failed.
[[nodiscard]] std::optional<std::string> mcp_oauth_ensure_access_token(
    const McpServerConfig& server, const McpOAuthStore& store,
    std::string* error = nullptr);

// Forces one refresh-token exchange and updates the stored credentials.
bool mcp_oauth_refresh_access_token(const McpServerConfig& server,
                                    const McpOAuthStore& store,
                                    std::string* error = nullptr,
                                    std::string* new_access_token = nullptr);

} // namespace ymh
