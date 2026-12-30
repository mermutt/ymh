#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "ymh/core/logger.hpp"
#include "ymh/mcp/mcp_client.hpp"
#include "ymh/mcp/mcp_manager.hpp"
#include "ymh/mcp/mcp_transport.hpp"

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

} // namespace
