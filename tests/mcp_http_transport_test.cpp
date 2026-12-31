#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "ymh/core/logger.hpp"
#include "ymh/core/event_bus.hpp"
#include "ymh/cli/wiring.hpp"
#include "ymh/config/config.hpp"
#include "ymh/execution/environment.hpp"
#include "ymh/execution/resource_governor.hpp"
#include "ymh/llm/llm_runtime.hpp"
#include "ymh/mcp/mcp_client.hpp"
#include "ymh/mcp/mcp_manager.hpp"
#include "ymh/mcp/mcp_oauth.hpp"
#include "ymh/mcp/mcp_transport.hpp"
#include "ymh/tools/tool_registry.hpp"
#include "test_support.hpp"

namespace {

using namespace std::chrono_literals;

struct HttpRequest {
    std::string method;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    [[nodiscard]] std::string header(std::string_view name) const {
        std::string lowered(name);
        for (char& c : lowered) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        for (const auto& [key, value] : headers) {
            std::string key_lower = key;
            for (char& c : key_lower) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (key_lower == lowered) {
                return value;
            }
        }
        return {};
    }
};

struct HttpResponse {
    int         status = 200;
    std::string content_type = "application/json";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool        chunked_keep_open = false;
};

class LocalHttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    explicit LocalHttpServer(Handler handler) : handler_(std::move(handler)) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        EXPECT_GE(fd_, 0);
        int enable = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        EXPECT_EQ(::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        EXPECT_EQ(::listen(fd_, 8), 0);
        socklen_t length = sizeof(address);
        EXPECT_EQ(::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length), 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { serve(); });
    }

    ~LocalHttpServer() {
        stop_ = true;
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    [[nodiscard]] std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/mcp";
    }

    std::vector<HttpRequest> requests;

private:
    static bool readRequest(int fd, HttpRequest& request) {
        std::string raw;
        char        buffer[4096];
        std::size_t header_end = std::string::npos;
        while (header_end == std::string::npos) {
            const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
            if (count <= 0) {
                return false;
            }
            raw.append(buffer, static_cast<std::size_t>(count));
            header_end = raw.find("\r\n\r\n");
        }
        const std::string head = raw.substr(0, header_end);
        const std::size_t first_line_end = head.find("\r\n");
        const std::string first = head.substr(0, first_line_end);
        const std::size_t space1 = first.find(' ');
        const std::size_t space2 = first.find(' ', space1 + 1);
        request.method = first.substr(0, space1);
        request.path = first.substr(space1 + 1, space2 - space1 - 1);
        std::size_t position = first_line_end == std::string::npos ? head.size()
                                                                   : first_line_end + 2;
        while (position < head.size()) {
            const std::size_t end = head.find("\r\n", position);
            const std::string line = head.substr(position, end - position);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::size_t begin = colon + 1;
                while (begin < line.size() &&
                       std::isspace(static_cast<unsigned char>(line[begin])) != 0) {
                    ++begin;
                }
                request.headers.emplace_back(line.substr(0, colon), line.substr(begin));
            }
            if (end == std::string::npos) {
                break;
            }
            position = end + 2;
        }
        std::size_t content_length = 0;
        for (const auto& [name, value] : request.headers) {
            std::string lowered = name;
            for (char& c : lowered) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (lowered == "content-length") {
                content_length = static_cast<std::size_t>(std::stoul(value));
            }
        }
        request.body = raw.substr(header_end + 4);
        while (request.body.size() < content_length) {
            const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
            if (count <= 0) {
                return false;
            }
            request.body.append(buffer, static_cast<std::size_t>(count));
        }
        return true;
    }

    void serve() {
        while (!stop_) {
            const int client = ::accept(fd_, nullptr, nullptr);
            if (client < 0) {
                if (stop_) {
                    break;
                }
                continue;
            }
            HttpRequest request;
            if (!readRequest(client, request)) {
                ::close(client);
                continue;
            }
            {
                const std::lock_guard lock(mutex_);
                requests.push_back(request);
            }
            const HttpResponse response = handler_(request);
            std::string out = "HTTP/1.1 " + std::to_string(response.status) + " OK\r\n";
            out += "Content-Type: " + response.content_type + "\r\n";
            for (const auto& [name, value] : response.headers) {
                out += name + ": " + value + "\r\n";
            }
            if (response.chunked_keep_open) {
                out += "Transfer-Encoding: chunked\r\n\r\n";
                out += std::to_string(response.body.size()) + "\r\n" + response.body + "\r\n";
            } else {
                out += "Content-Length: " + std::to_string(response.body.size()) + "\r\n\r\n";
                out += response.body;
            }
            (void)::send(client, out.data(), out.size(), 0);
            if (response.chunked_keep_open) {
                std::this_thread::sleep_for(500ms);
            }
            ::close(client);
        }
    }

    Handler           handler_;
    int               fd_ = -1;
    int               port_ = 0;
    std::thread       thread_;
    std::atomic<bool> stop_{false};
    std::mutex        mutex_;
};

TEST(HttpMcpTransportTest, InitializeListAndSseResponse) {
    ::setenv("MCP_HTTP_TEST_TOKEN", "secret-token", 1);
    auto server = std::make_unique<LocalHttpServer>([](const HttpRequest& request) {
        const nlohmann::json message = nlohmann::json::parse(request.body);
        const std::string method = message.value("method", std::string{});
        if (method == "initialize") {
            HttpResponse response;
            response.headers.emplace_back("Mcp-Session-Id", "session-1");
            response.body = nlohmann::json{
                {"jsonrpc", "2.0"},
                {"id", message["id"]},
                {"result", {{"protocolVersion", "2025-06-18"},
                            {"capabilities", nlohmann::json::object()},
                            {"serverInfo", {{"name", "remote"}, {"version", "1.0"}}}}}}
                                .dump();
            return response;
        }
        if (method == "notifications/initialized") {
            HttpResponse response;
            response.status = 202;
            response.body.clear();
            return response;
        }
        if (method == "tools/list") {
            HttpResponse response;
            response.content_type = "text/event-stream";
            const nlohmann::json notification = {
                {"jsonrpc", "2.0"},
                {"method", "notifications/message"},
                {"params", {{"level", "info"}, {"data", "hello"}}}};
            const nlohmann::json reply = {
                {"jsonrpc", "2.0"},
                {"id", message["id"]},
                {"result", {{"tools", nlohmann::json::array(
                                         {{{"name", "echo"},
                                           {"description", "echo"},
                                           {"inputSchema",
                                            {{"type", "object"},
                                             {"properties", nlohmann::json::object()}}}}})}}}};
            response.body = "event: message\ndata: " + notification.dump() +
                            "\n\nevent: message\ndata: " + reply.dump() + "\n\n";
            return response;
        }
        HttpResponse response;
        response.body = nlohmann::json{{"jsonrpc", "2.0"},
                                       {"id", message.value("id", nlohmann::json{})},
                                       {"result", nlohmann::json::object()}}
                            .dump();
        return response;
    });

    ymh::McpServerConfig config;
    config.id.value = "remote";
    config.transport = ymh::McpTransportKind::HttpSse;
    config.url = server->url();
    config.header_env = {"Authorization=Bearer ${MCP_HTTP_TEST_TOKEN}"};
    ymh::McpConfig mcp_config;
    mcp_config.allow_network_servers = true;
    ymh::NullLogger logger;
    auto            transport =
        std::make_unique<ymh::HttpSseMcpTransport>(config, mcp_config, logger);
    auto client = ymh::make_mcp_client_with_transport(config, mcp_config, std::move(transport),
                                                      logger);
    client->start({}).get();
    const auto tools = client->listTools({}).get();
    ASSERT_EQ(tools.size(), 1u);
    EXPECT_EQ(tools.front().remote_name.value, "echo");
    client->shutdown(100ms).get();

    ASSERT_GE(server->requests.size(), 3u);
    EXPECT_EQ(server->requests[0].method, "POST");
    EXPECT_EQ(server->requests[0].path, "/mcp");
    EXPECT_EQ(server->requests[0].header("Authorization"), "Bearer secret-token");
    EXPECT_EQ(server->requests[0].header("Accept"), "application/json, text/event-stream");
    ASSERT_GE(server->requests.size(), 3u);
    EXPECT_EQ(server->requests[1].header("Mcp-Session-Id"), "session-1");
    EXPECT_EQ(server->requests[2].header("Mcp-Session-Id"), "session-1");
    EXPECT_EQ(server->requests[2].header("Mcp-Protocol-Version"), "2025-06-18");
}

TEST(HttpMcpTransportTest, ValidationRequiresNetworkOptInAndHeaders) {
    ymh::McpConfig                mcp;
    ymh::McpServerConfig          server;
    server.id.value = "remote";
    server.transport = ymh::McpTransportKind::HttpSse;
    server.url = "https://example.invalid/mcp";
    EXPECT_EQ(ymh::validate_mcp_server(server, mcp, ymh::ToolConfig{}),
              "http_sse requires allow_network_servers");
    mcp.allow_network_servers = true;
    EXPECT_TRUE(ymh::validate_mcp_server(server, mcp, ymh::ToolConfig{}).empty());
    server.url = "ftp://example.invalid/mcp";
    EXPECT_NE(ymh::validate_mcp_server(server, mcp, ymh::ToolConfig{}).find("must start"),
              std::string::npos);
    server.url = "https://example.invalid/mcp";
    ::unsetenv("MCP_HTTP_MISSING_HEADER");
    server.header_env = {"Authorization=Bearer ${MCP_HTTP_MISSING_HEADER}"};
    EXPECT_NE(ymh::validate_mcp_server(server, mcp, ymh::ToolConfig{}).find("missing environment"),
              std::string::npos);
}

std::unique_ptr<LocalHttpServer> make_resource_server() {
    return std::make_unique<LocalHttpServer>([](const HttpRequest& request) {
        const nlohmann::json message = nlohmann::json::parse(request.body);
        const std::string method = message.value("method", std::string{});
        const auto reply = [&message](nlohmann::json result) {
            HttpResponse response;
            response.body =
                nlohmann::json{{"jsonrpc", "2.0"},
                               {"id", message["id"]},
                               {"result", std::move(result)}}
                    .dump();
            return response;
        };
        if (method == "initialize") {
            nlohmann::json result;
            result["protocolVersion"] = "2025-06-18";
            result["capabilities"] = {
                {"tools", nlohmann::json::object()},
                {"resources", nlohmann::json::object()},
            };
            result["serverInfo"] = {{"name", "remote"}, {"version", "1.0"}};
            return reply(std::move(result));
        }
        if (method == "notifications/initialized") {
            HttpResponse response;
            response.status = 202;
            response.body.clear();
            return response;
        }
        if (method == "tools/list") {
            const nlohmann::json tool = {
                {"name", "echo"},
                {"description", "echo"},
                {"inputSchema",
                 {{"type", "object"}, {"properties", nlohmann::json::object()}}},
            };
            return reply({{"tools", nlohmann::json::array({tool})}});
        }
        if (method == "resources/list") {
            const nlohmann::json resource = {
                {"uri", "skill://remote/SKILL.md"},
                {"name", "remote"},
                {"description", "How to use the remote server"},
                {"mimeType", "text/markdown"},
            };
            return reply({{"resources", nlohmann::json::array({resource})}});
        }
        if (method == "resources/read") {
            const nlohmann::json content = {
                {"uri", "skill://remote/SKILL.md"},
                {"mimeType", "text/markdown"},
                {"text", "# Remote skill"},
            };
            return reply({{"contents", nlohmann::json::array({content})}});
        }
        HttpResponse response;
        response.status = 404;
        response.body = "{}";
        return response;
    });
}

TEST(HttpMcpTransportTest, ResourcesListedReadAndExposedAsTool) {
    ymh_test::TempWorkspace temp;
    auto server = make_resource_server();
    ymh::McpConfig mcp_config;
    mcp_config.allow_network_servers = true;
    ymh::McpServerConfig config;
    config.id.value = "remote";
    config.transport = ymh::McpTransportKind::HttpSse;
    config.url = server->url();
    ymh::NullLogger logger;

    {
        auto transport = std::make_unique<ymh::HttpSseMcpTransport>(config, mcp_config,
                                                                   logger);
        auto client = ymh::make_mcp_client_with_transport(
            config, mcp_config, std::move(transport), logger);
        client->start({}).get();
        const auto resources = client->listResources({}).get();
        ASSERT_EQ(resources.size(), 1u);
        EXPECT_EQ(resources.front().uri, "skill://remote/SKILL.md");
        EXPECT_EQ(resources.front().name, "remote");
        EXPECT_EQ(resources.front().mime_type, "text/markdown");
        const auto read = client->readResource(resources.front().uri, {}).get();
        ASSERT_EQ(read.contents.size(), 1u);
        EXPECT_TRUE(read.contents.front().has_text);
        EXPECT_EQ(read.contents.front().text, "# Remote skill");
        client->shutdown(100ms).get();
    }

    ymh::LocalEnvironment env(temp.root);
    ymh::ResourceGovernor governor;
    ymh::EventBus          bus;
    ymh::ToolRegistry      registry;
    mcp_config.servers.push_back(config);
    ymh::McpManager manager(mcp_config, ymh::ToolConfig{}, env, governor, registry, bus,
                            logger);
    manager.start({}).get();
    const auto statuses = manager.statuses();
    ASSERT_EQ(statuses.size(), 1u);
    EXPECT_EQ(statuses.front().state, ymh::McpServerState::Ready);
    EXPECT_EQ(statuses.front().tool_count, 2u);
    EXPECT_TRUE(registry.contains(ymh::ToolName{"mcp.remote.read_resource"}));
    auto* tool = registry.find(ymh::ToolName{"mcp.remote.read_resource"});
    ASSERT_NE(tool, nullptr);
    const auto schema = tool->schema();
    EXPECT_NE(schema.description.find("skill://remote/SKILL.md"), std::string::npos);
    EXPECT_NE(schema.description.find("How to use the remote server"), std::string::npos);
    auto* echo = registry.find(ymh::ToolName{"mcp.remote.echo"});
    ASSERT_NE(echo, nullptr);
    EXPECT_EQ(echo->schema().description, "echo");
    manager.shutdown(100ms).get();
}

std::string test_base64(std::string_view input, bool url_safe, bool padded) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t index = 0;
    while (index + 2 < input.size()) {
        const auto a = static_cast<unsigned char>(input[index++]);
        const auto b = static_cast<unsigned char>(input[index++]);
        const auto c = static_cast<unsigned char>(input[index++]);
        out.push_back(kTable[(a >> 2) & 0x3F]);
        out.push_back(kTable[((a & 0x3) << 4) | ((b >> 4) & 0xF)]);
        out.push_back(kTable[((b & 0xF) << 2) | ((c >> 6) & 0x3)]);
        out.push_back(kTable[c & 0x3F]);
    }
    const std::size_t remaining = input.size() - index;
    if (remaining == 1) {
        const auto a = static_cast<unsigned char>(input[index]);
        out.push_back(kTable[(a >> 2) & 0x3F]);
        out.push_back(kTable[(a & 0x3) << 4]);
        if (padded) {
            out += "==";
        }
    } else if (remaining == 2) {
        const auto a = static_cast<unsigned char>(input[index]);
        const auto b = static_cast<unsigned char>(input[index + 1]);
        out.push_back(kTable[(a >> 2) & 0x3F]);
        out.push_back(kTable[((a & 0x3) << 4) | ((b >> 4) & 0xF)]);
        out.push_back(kTable[(b & 0xF) << 2]);
        if (padded) {
            out.push_back('=');
        }
    }
    if (url_safe) {
        for (char& c : out) {
            if (c == '+') {
                c = '-';
            } else if (c == '/') {
                c = '_';
            }
        }
    }
    return out;
}

std::string test_pkce_challenge(std::string_view verifier) {
    const std::string hex = ymh::sha256_hex(verifier);
    std::string bytes;
    const auto hex_value = [](char digit) {
        return digit >= '0' && digit <= '9' ? digit - '0' : digit - 'a' + 10;
    };
    for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
        bytes.push_back(static_cast<char>((hex_value(hex[index]) << 4) |
                                          hex_value(hex[index + 1])));
    }
    return test_base64(bytes, true, false);
}

std::string test_url_decode(std::string_view value) {
    std::string out;
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '%' && index + 2 < value.size()) {
            const auto hex = [](char c) {
                return c >= '0' && c <= '9' ? c - '0'
                         : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                : c - 'A' + 10;
            };
            out.push_back(static_cast<char>((hex(value[index + 1]) << 4) |
                                            hex(value[index + 2])));
            index += 2;
        } else {
            out.push_back(value[index] == '+' ? ' ' : value[index]);
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> test_parse_query(std::string_view query) {
    std::vector<std::pair<std::string, std::string>> result;
    std::size_t start = 0;
    while (start <= query.size()) {
        const std::size_t amp = query.find('&', start);
        const std::string_view pair =
            amp == std::string_view::npos ? query.substr(start) : query.substr(start, amp - start);
        if (!pair.empty()) {
            const std::size_t equals = pair.find('=');
            if (equals == std::string_view::npos) {
                result.emplace_back(test_url_decode(pair), std::string{});
            } else {
                result.emplace_back(test_url_decode(pair.substr(0, equals)),
                                    test_url_decode(pair.substr(equals + 1)));
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        start = amp + 1;
    }
    return result;
}

std::optional<std::string> test_query_value(
    const std::vector<std::pair<std::string, std::string>>& params, std::string_view key) {
    for (const auto& [name, value] : params) {
        if (name == key) {
            return value;
        }
    }
    return std::nullopt;
}

struct OAuthTestState {
    std::mutex  mutex;
    int         register_calls = 0;
    int         token_calls = 0;
    int         refresh_calls = 0;
    std::string valid_token{"tok1"};
    std::string expected_client_id;
    std::string expected_secret;
    bool        expect_basic_auth = false;
    std::string redirect_uri;
    std::string callback_url;
    std::string code_challenge;
    std::string code_challenge_method;
    std::string scope;
    std::string resource;
    std::string auth_client_id;
    bool        pkce_ok = false;
    bool        basic_ok = false;
    std::string token_redirect_uri;
    std::string refresh_token_value;
};

std::string host_from_request(const HttpRequest& request) {
    return request.header("Host");
}

std::unique_ptr<LocalHttpServer> make_oauth_server(OAuthTestState& state) {
    return std::make_unique<LocalHttpServer>([&state](const HttpRequest& request) {
        auto response_json = [](int status, const nlohmann::json& body) {
            HttpResponse response;
            response.status = status;
            response.body = body.dump();
            return response;
        };
        const std::string path = request.path.substr(0, request.path.find('?'));
        const std::string origin = "http://" + host_from_request(request);
        if (request.method == "GET" && path == "/.well-known/oauth-protected-resource/mcp") {
            return response_json(
                200, {{"resource", origin + "/mcp"},
                      {"authorization_servers", nlohmann::json::array({origin})},
                      {"scopes_supported", nlohmann::json::array({"mcp:read"})}});
        }
        if (request.method == "GET" && path == "/.well-known/oauth-authorization-server") {
            return response_json(
                200,
                {{"issuer", origin},
                 {"authorization_endpoint", origin + "/authorize"},
                 {"token_endpoint", origin + "/token"},
                 {"registration_endpoint", origin + "/register"},
                 {"scopes_supported", nlohmann::json::array({"mcp:read", "offline_access"})},
                 {"token_endpoint_auth_methods_supported",
                  nlohmann::json::array({"none", "client_secret_basic"})}});
        }
        if (request.method == "POST" && path == "/register") {
            const nlohmann::json body = nlohmann::json::parse(request.body);
            EXPECT_TRUE(body.contains("redirect_uris") && body["redirect_uris"].is_array() &&
                        !body["redirect_uris"].empty());
            const std::string redirect =
                body.contains("redirect_uris") && body["redirect_uris"].is_array() &&
                        !body["redirect_uris"].empty()
                    ? body["redirect_uris"][0].get<std::string>()
                    : std::string{};
            EXPECT_EQ(redirect.rfind("http://localhost:", 0), 0u);
            EXPECT_NE(redirect.find("/callback"), std::string::npos);
            {
                const std::lock_guard lock(state.mutex);
                ++state.register_calls;
            }
            return response_json(
                201,
                {{"client_id", "dyn-client"},
                 {"client_secret", "dyn-secret"},
                 {"token_endpoint_auth_method", "client_secret_basic"}});
        }
        if (request.method == "POST" && path == "/token") {
            const auto form = test_parse_query(request.body);
            const std::string grant_type =
                test_query_value(form, "grant_type").value_or("");
            HttpResponse response;
            response.status = 200;
            {
                const std::lock_guard lock(state.mutex);
                ++state.token_calls;
                const std::string client_id =
                    test_query_value(form, "client_id").value_or("");
                const std::string authorization = request.header("Authorization");
                if (state.expect_basic_auth) {
                    const std::string expected = "Basic " +
                        test_base64(state.expected_client_id + ":" + state.expected_secret,
                                    false, true);
                    state.basic_ok = authorization == expected;
                    EXPECT_TRUE(state.basic_ok) << authorization;
                } else {
                    EXPECT_EQ(client_id, state.expected_client_id);
                }
                if (grant_type == "authorization_code") {
                    EXPECT_EQ(test_query_value(form, "redirect_uri").value_or(""),
                              state.redirect_uri);
                    const std::string verifier =
                        test_query_value(form, "code_verifier").value_or("");
                    state.pkce_ok = !verifier.empty() &&
                                    test_pkce_challenge(verifier) == state.code_challenge;
                    EXPECT_TRUE(state.pkce_ok);
                    EXPECT_EQ(test_query_value(form, "resource").value_or(""),
                              state.resource);
                    response.body =
                        nlohmann::json{{"access_token", "tok1"},
                                       {"refresh_token", "ref1"},
                                       {"token_type", "Bearer"},
                                       {"expires_in", 3600},
                                       {"scope", "mcp:read"}}
                            .dump();
                } else if (grant_type == "refresh_token") {
                    ++state.refresh_calls;
                    EXPECT_EQ(test_query_value(form, "refresh_token").value_or(""),
                              state.refresh_token_value);
                    response.body =
                        nlohmann::json{{"access_token", "tok2"},
                                       {"refresh_token", "ref2"},
                                       {"token_type", "Bearer"},
                                       {"expires_in", 3600},
                                       {"scope", "mcp:read"}}
                            .dump();
                } else {
                    response.status = 400;
                    response.body = "{\"error\":\"unsupported_grant_type\"}";
                }
            }
            return response;
        }
        if (request.method == "POST" && path == "/mcp") {
            bool authorized = false;
            {
                const std::lock_guard lock(state.mutex);
                authorized =
                    request.header("Authorization") == "Bearer " + state.valid_token;
            }
            if (!authorized) {
                HttpResponse response;
                response.status = 401;
                response.headers.emplace_back(
                    "WWW-Authenticate",
                    "Bearer resource_metadata=\"" + origin +
                        "/.well-known/oauth-protected-resource/mcp\", scope=\"mcp:read\"");
                return response;
            }
            const nlohmann::json message = nlohmann::json::parse(request.body);
            const std::string method = message.value("method", std::string{});
            if (method == "initialize") {
                return response_json(
                    200,
                    {{"jsonrpc", "2.0"},
                     {"id", message["id"]},
                     {"result",
                      {{"protocolVersion", "2025-06-18"},
                       {"capabilities", nlohmann::json::object()},
                       {"serverInfo", {{"name", "oauth"}, {"version", "1"}}}}}});
            }
            if (method == "notifications/initialized") {
                HttpResponse response;
                response.status = 202;
                response.body.clear();
                return response;
            }
            if (method == "tools/list") {
                return response_json(
                    200,
                    {{"jsonrpc", "2.0"},
                     {"id", message["id"]},
                     {"result",
                      {{"tools", nlohmann::json::array(
                                      {{{"name", "ping"},
                                        {"description", "ping"},
                                        {"inputSchema",
                                         {{"type", "object"},
                                          {"properties", nlohmann::json::object()}}}}})}}}});
            }
        }
        HttpResponse response;
        response.status = 404;
        response.body = "{}";
        return response;
    });
}

void send_test_callback(const std::string& callback_url, const std::string& state) {
    const std::string prefix = "http://localhost:";
    const std::size_t colon = callback_url.find(prefix);
    if (colon == std::string::npos) {
        return;
    }
    const std::size_t port_start = colon + prefix.size();
    const std::size_t slash = callback_url.find('/', port_start);
    const int port =
        std::stoi(callback_url.substr(port_start, slash - port_start));
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
        const std::string request =
            "GET /callback?code=auth-code-1&state=" + state +
            " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        (void)::send(fd, request.data(), request.size(), 0);
        char buffer[1024];
        (void)::recv(fd, buffer, sizeof(buffer), 0);
    }
    ::close(fd);
}

void hook_authorization_url(OAuthTestState& state, const std::string& url) {
    const std::size_t question = url.find('?');
    EXPECT_NE(question, std::string::npos);
    const auto params = test_parse_query(url.substr(question + 1));
    const std::string redirect_uri =
        test_query_value(params, "redirect_uri").value_or("");
    const std::string state_value = test_query_value(params, "state").value_or("");
    {
        const std::lock_guard lock(state.mutex);
        state.redirect_uri = redirect_uri;
        state.callback_url = redirect_uri + "?code=auth-code-1&state=" + state_value;
        state.code_challenge =
            test_query_value(params, "code_challenge").value_or("");
        state.code_challenge_method =
            test_query_value(params, "code_challenge_method").value_or("");
        state.scope = test_query_value(params, "scope").value_or("");
        state.resource = test_query_value(params, "resource").value_or("");
        state.auth_client_id = test_query_value(params, "client_id").value_or("");
    }
    std::thread([redirect_uri, state_value] {
        std::this_thread::sleep_for(20ms);
        send_test_callback(redirect_uri, state_value);
    }).detach();
}

class ScopedEnvVar {
public:
    ScopedEnvVar(std::string name, std::string value)
        : name_(std::move(name)) {
        const char* old = std::getenv(name_.c_str());
        if (old != nullptr) {
            old_ = std::string{old};
        }
        ::setenv(name_.c_str(), value.c_str(), 1);
    }
    ~ScopedEnvVar() {
        if (old_.has_value()) {
            ::setenv(name_.c_str(), old_->c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
private:
    std::string               name_;
    std::optional<std::string> old_;
};

TEST(HttpMcpTransportTest, OAuthLoginConfiguredClientAndTokenRefresh) {
    ymh_test::TempWorkspace temp;
    const auto store_path = temp.root / "mcp-oauth.json";
    const ScopedEnvVar store_env("YMH_MCP_OAUTH_STORE", store_path.string());
    OAuthTestState state;
    state.expected_client_id = "id-prod-agent-claude-code";
    state.refresh_token_value = "ref1";
    auto server = make_oauth_server(state);

    ymh::McpOAuthLoginOptions options;
    options.server_id = "remote";
    options.server_url = server->url();
    options.oauth.enabled = true;
    options.oauth.client_id = "id-prod-agent-claude-code";
    options.no_browser = true;
    std::ostringstream out;
    std::ostringstream err;
    options.out = &out;
    options.err = &err;
    options.on_authorization_url = [&state](const std::string& url) {
        hook_authorization_url(state, url);
    };
    const ymh::McpOAuthCredentials credentials = ymh::mcp_oauth_login(options);
    EXPECT_EQ(credentials.tokens.access_token, "tok1");
    EXPECT_EQ(credentials.tokens.refresh_token, "ref1");
    EXPECT_EQ(credentials.client_id, "id-prod-agent-claude-code");
    EXPECT_EQ(state.code_challenge_method, "S256");
    EXPECT_EQ(state.auth_client_id, "id-prod-agent-claude-code");
    EXPECT_EQ(state.resource, server->url());
    EXPECT_NE(state.scope.find("mcp:read"), std::string::npos);
    EXPECT_NE(state.scope.find("offline_access"), std::string::npos);
    EXPECT_EQ(state.register_calls, 0);
    EXPECT_EQ(state.token_calls, 1);
    EXPECT_TRUE(state.pkce_ok);

    struct stat info {};
    ASSERT_EQ(::stat(store_path.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0600);

    {
        const std::lock_guard lock(state.mutex);
        state.valid_token = "tok2";
    }
    ymh::McpServerConfig config;
    config.id.value = "remote";
    config.transport = ymh::McpTransportKind::HttpSse;
    config.url = server->url();
    config.oauth.enabled = true;
    config.oauth.client_id = "id-prod-agent-claude-code";
    ymh::McpConfig mcp_config;
    mcp_config.allow_network_servers = true;
    ymh::NullLogger logger;
    auto transport =
        std::make_unique<ymh::HttpSseMcpTransport>(config, mcp_config, logger);
    auto client = ymh::make_mcp_client_with_transport(config, mcp_config,
                                                      std::move(transport), logger);
    client->start({}).get();
    const auto tools = client->listTools({}).get();
    ASSERT_EQ(tools.size(), 1u);
    EXPECT_EQ(tools.front().remote_name.value, "ping");
    client->shutdown(100ms).get();
    EXPECT_EQ(state.refresh_calls, 1);
    EXPECT_EQ(state.token_calls, 2);
    const auto stored = ymh::McpOAuthStore{store_path}.load("remote");
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->tokens.access_token, "tok2");
    EXPECT_EQ(stored->tokens.refresh_token, "ref2");

    ASSERT_TRUE(ymh::mcp_oauth_logout("remote"));
    EXPECT_FALSE(ymh::McpOAuthStore{store_path}.load("remote").has_value());
}

TEST(HttpMcpTransportTest, OAuthDynamicRegistrationStoresSecretForRefresh) {
    ymh_test::TempWorkspace temp;
    const auto store_path = temp.root / "mcp-oauth.json";
    const ScopedEnvVar store_env("YMH_MCP_OAUTH_STORE", store_path.string());
    OAuthTestState state;
    state.expected_client_id = "dyn-client";
    state.expected_secret = "dyn-secret";
    state.expect_basic_auth = true;
    state.refresh_token_value = "ref1";
    auto server = make_oauth_server(state);

    ymh::McpOAuthLoginOptions options;
    options.server_id = "remote";
    options.server_url = server->url();
    options.oauth.enabled = true;
    options.no_browser = true;
    std::ostringstream out;
    std::ostringstream err;
    options.out = &out;
    options.err = &err;
    options.on_authorization_url = [&state](const std::string& url) {
        hook_authorization_url(state, url);
    };
    const ymh::McpOAuthCredentials credentials = ymh::mcp_oauth_login(options);
    EXPECT_EQ(state.register_calls, 1);
    EXPECT_EQ(credentials.client_id, "dyn-client");
    EXPECT_EQ(credentials.client_secret, "dyn-secret");
    EXPECT_EQ(credentials.token_endpoint_auth_method, "client_secret_basic");
    EXPECT_TRUE(state.basic_ok);
    EXPECT_TRUE(state.pkce_ok);

    ymh::McpServerConfig config;
    config.id.value = "remote";
    config.transport = ymh::McpTransportKind::HttpSse;
    config.url = server->url();
    config.oauth.enabled = true;
    ymh::McpConfig mcp_config;
    mcp_config.allow_network_servers = true;
    std::string refresh_error;
    std::string new_token;
    const ymh::McpOAuthStore store{store_path};
    ASSERT_TRUE(ymh::mcp_oauth_refresh_access_token(config, store, &refresh_error,
                                                    &new_token))
        << refresh_error;
    EXPECT_EQ(new_token, "tok2");
    EXPECT_EQ(state.refresh_calls, 1);
    EXPECT_TRUE(state.basic_ok);
}

TEST(HttpMcpTransportTest, ConfigAcceptsClaudeClientIdAndOAuthObject) {
    ymh_test::TempWorkspace temp;
    const auto config_path = temp.root / "config.jsonc";
    {
        std::ofstream output(config_path);
        output << R"JSON({
          "mcp": { "allow_network_servers": true },
          "mcp_servers": {
            "claude": {
              "type": "http",
              "url": "https://confmcp.example/mcp",
              "clientId": "id-prod-agent-claude-code"
            },
            "full": {
              "type": "http",
              "url": "https://another.example/mcp",
              "oauth": {
                "clientId": "client-2",
                "clientSecretEnv": "MCP_TEST_CLIENT_SECRET",
                "callbackPort": 8080,
                "authServerMetadataUrl": "https://auth.example/.well-known/openid-configuration",
                "scopes": "read write"
              }
            }
          }
        })JSON";
    }
    ymh::Config config;
    ymh::apply_jsonc_file(config, config_path, true);
    ASSERT_EQ(config.mcp.servers.size(), 2u);
    bool saw_claude = false;
    bool saw_full = false;
    for (const auto& server : config.mcp.servers) {
        if (server.id == "claude") {
            saw_claude = true;
            EXPECT_EQ(server.transport, "http_sse");
            EXPECT_TRUE(server.oauth.enabled);
            EXPECT_EQ(server.oauth.client_id, "id-prod-agent-claude-code");
        } else if (server.id == "full") {
            saw_full = true;
            EXPECT_TRUE(server.oauth.enabled);
            EXPECT_EQ(server.oauth.client_id, "client-2");
            EXPECT_EQ(server.oauth.client_secret_env, "MCP_TEST_CLIENT_SECRET");
            EXPECT_EQ(server.oauth.callback_port, 8080);
            EXPECT_EQ(server.oauth.auth_server_metadata_url,
                      "https://auth.example/.well-known/openid-configuration");
            EXPECT_EQ(server.oauth.scopes, "read write");
        }
    }
    EXPECT_TRUE(saw_claude);
    EXPECT_TRUE(saw_full);
    const ymh::McpConfig mapped = ymh::to_mcp_config(config);
    ASSERT_EQ(mapped.servers.size(), 2u);
    for (const auto& server : mapped.servers) {
        if (server.id.value == "full") {
            EXPECT_EQ(server.oauth.client_secret_env, "MCP_TEST_CLIENT_SECRET");
            EXPECT_EQ(server.oauth.callback_port, 8080);
        }
    }
}

} // namespace
