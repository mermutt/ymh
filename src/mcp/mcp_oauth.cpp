#include "ymh/mcp/mcp_oauth.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <curl/curl.h>

#include <nlohmann/json.hpp>

#include "ymh/core/version.hpp"
#include "ymh/execution/errors.hpp"
#include "ymh/llm/curl_init.hpp"
#include "ymh/llm/llm_runtime.hpp"
#include "ymh/mcp/mcp_transport.hpp"

namespace ymh {
namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxOAuthResponseBytes = 4u * 1024u * 1024u;

[[noreturn]] void oauth_fail(McpErrorCode code, const std::string& message) {
    throw McpError{code, bound_mcp_reason(message)};
}

std::string lower_copy(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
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

std::string url_encode(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for (const unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string url_decode(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        const char c = value[index];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && index + 2 < value.size() &&
                   std::isxdigit(static_cast<unsigned char>(value[index + 1])) != 0 &&
                   std::isxdigit(static_cast<unsigned char>(value[index + 2])) != 0) {
            const auto hex_value = [](char digit) {
                if (digit >= '0' && digit <= '9') {
                    return digit - '0';
                }
                return std::tolower(static_cast<unsigned char>(digit)) - 'a' + 10;
            };
            out.push_back(static_cast<char>((hex_value(value[index + 1]) << 4) |
                                            hex_value(value[index + 2])));
            index += 2;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string form_encode_pairs(
    const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string body;
    for (const auto& [name, value] : fields) {
        if (!body.empty()) {
            body.push_back('&');
        }
        body += url_encode(name);
        body.push_back('=');
        body += url_encode(value);
    }
    return body;
}

std::string base64_encode(std::string_view input, bool url_safe, bool padded) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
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

std::string random_token(std::size_t bytes) {
    std::string raw(bytes, '\0');
    {
        std::ifstream urandom("/dev/urandom", std::ios::binary);
        if (urandom && urandom.read(raw.data(), static_cast<std::streamsize>(bytes))) {
            return base64_encode(raw, true, false);
        }
    }
    std::random_device device;
    for (char& c : raw) {
        c = static_cast<char>(device() & 0xFF);
    }
    return base64_encode(raw, true, false);
}

std::string pkce_challenge(std::string_view verifier) {
    const std::string hex = sha256_hex(verifier);
    std::string bytes;
    bytes.reserve(hex.size() / 2);
    const auto hex_value = [](char digit) {
        if (digit >= '0' && digit <= '9') {
            return digit - '0';
        }
        return std::tolower(static_cast<unsigned char>(digit)) - 'a' + 10;
    };
    for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
        bytes.push_back(static_cast<char>((hex_value(hex[index]) << 4) |
                                          hex_value(hex[index + 1])));
    }
    return base64_encode(bytes, true, false);
}

struct ParsedUrl {
    std::string scheme;
    std::string host_port;
    std::string host;
    std::string path;
    std::string query;

    [[nodiscard]] std::string origin() const { return scheme + "://" + host_port; }
};

std::string strip_host_port(const std::string& host_port) {
    if (!host_port.empty() && host_port.front() == '[') {
        const std::size_t close = host_port.find(']');
        return close == std::string::npos ? host_port : host_port.substr(0, close + 1);
    }
    const std::size_t colon = host_port.rfind(':');
    return colon == std::string::npos ? host_port : host_port.substr(0, colon);
}

bool parse_http_url(std::string_view url, ParsedUrl& out) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos) {
        return false;
    }
    out.scheme = lower_copy(url.substr(0, scheme_end));
    if (out.scheme != "http" && out.scheme != "https") {
        return false;
    }
    std::string_view rest = url.substr(scheme_end + 3);
    const std::size_t fragment = rest.find('#');
    if (fragment != std::string_view::npos) {
        rest = rest.substr(0, fragment);
    }
    const std::size_t authority_end = rest.find_first_of("/?");
    std::string_view authority =
        authority_end == std::string_view::npos ? rest : rest.substr(0, authority_end);
    const std::size_t at = authority.rfind('@');
    if (at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    if (authority.empty()) {
        return false;
    }
    out.host_port = std::string{authority};
    out.host = strip_host_port(out.host_port);
    std::string_view remainder =
        authority_end == std::string_view::npos ? std::string_view{} : rest.substr(authority_end);
    const std::size_t query_pos = remainder.find('?');
    std::string_view path =
        query_pos == std::string_view::npos ? remainder : remainder.substr(0, query_pos);
    out.path = path.empty() ? std::string{"/"} : std::string{path};
    out.query = query_pos == std::string_view::npos
                    ? std::string{}
                    : std::string{remainder.substr(query_pos + 1)};
    return true;
}

bool is_loopback_host(std::string_view host) {
    const std::string lowered = lower_copy(host);
    if (lowered == "localhost" || lowered == "[::1]" || lowered == "::1") {
        return true;
    }
    return lowered.rfind("127.", 0) == 0;
}

bool is_secure_url(const std::string& url) {
    ParsedUrl parsed;
    if (!parse_http_url(url, parsed)) {
        return false;
    }
    return parsed.scheme == "https" || is_loopback_host(parsed.host);
}

std::string well_known_url(const ParsedUrl& base, std::string_view suffix,
                           bool path_after) {
    std::string url = base.origin() + std::string{suffix};
    if (path_after && base.path != "/") {
        url += base.path;
    }
    return url;
}

std::string strip_trailing_slash(std::string value) {
    while (value.size() > 1 && value.back() == '/') {
        value.pop_back();
    }
    return value;
}

bool same_url(const std::string& left, const std::string& right) {
    return strip_trailing_slash(left) == strip_trailing_slash(right);
}

std::string join_strings(const std::vector<std::string>& values, std::string_view separator) {
    std::string out;
    for (const std::string& value : values) {
        if (!out.empty()) {
            out += separator;
        }
        out += value;
    }
    return out;
}

bool contains_string(const std::vector<std::string>& values, std::string_view needle) {
    return std::find(values.begin(), values.end(), needle) != values.end();
}

void append_unique(std::vector<std::string>& values, const std::string& value) {
    if (value.empty()) {
        return;
    }
    if (std::find(values.begin(), values.end(), value) == values.end()) {
        values.push_back(value);
    }
}

std::vector<std::pair<std::string, std::string>> parse_query_string(std::string_view query) {
    std::vector<std::pair<std::string, std::string>> params;
    std::size_t start = 0;
    while (start <= query.size()) {
        const std::size_t amp = query.find('&', start);
        const std::string_view pair =
            amp == std::string_view::npos ? query.substr(start) : query.substr(start, amp - start);
        if (!pair.empty()) {
            const std::size_t equals = pair.find('=');
            if (equals == std::string_view::npos) {
                params.emplace_back(url_decode(pair), std::string{});
            } else {
                params.emplace_back(url_decode(pair.substr(0, equals)),
                                    url_decode(pair.substr(equals + 1)));
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        start = amp + 1;
    }
    return params;
}

std::optional<std::string> query_param(
    const std::vector<std::pair<std::string, std::string>>& params, std::string_view name) {
    for (const auto& [key, value] : params) {
        if (key == name) {
            return value;
        }
    }
    return std::nullopt;
}

std::string find_header_value(
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view name) {
    const std::string lowered = lower_copy(name);
    std::string result;
    for (const auto& [key, value] : headers) {
        if (lower_copy(key) == lowered) {
            if (!result.empty()) {
                result += ", ";
            }
            result += value;
        }
    }
    return result;
}

bool starts_with_ci(std::string_view text, std::size_t position, std::string_view needle) {
    if (position + needle.size() > text.size()) {
        return false;
    }
    for (std::size_t index = 0; index < needle.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(text[position + index])) !=
            std::tolower(static_cast<unsigned char>(needle[index]))) {
            return false;
        }
    }
    return true;
}

std::string www_auth_param(std::string_view header, std::string_view key) {
    for (std::size_t index = 0; index < header.size(); ++index) {
        if (!starts_with_ci(header, index, key)) {
            continue;
        }
        if (index > 0) {
            const char previous = header[index - 1];
            if (std::isalnum(static_cast<unsigned char>(previous)) != 0 || previous == '_' ||
                previous == '-') {
                continue;
            }
        }
        std::size_t pos = index + key.size();
        while (pos < header.size() && std::isspace(static_cast<unsigned char>(header[pos])) != 0) {
            ++pos;
        }
        if (pos >= header.size() || header[pos] != '=') {
            continue;
        }
        ++pos;
        while (pos < header.size() && std::isspace(static_cast<unsigned char>(header[pos])) != 0) {
            ++pos;
        }
        if (pos >= header.size()) {
            return {};
        }
        if (header[pos] == '"') {
            ++pos;
            std::string value;
            while (pos < header.size() && header[pos] != '"') {
                if (header[pos] == '\\' && pos + 1 < header.size()) {
                    ++pos;
                }
                value.push_back(header[pos++]);
            }
            return value;
        }
        const std::size_t start = pos;
        while (pos < header.size() && header[pos] != ',' &&
               std::isspace(static_cast<unsigned char>(header[pos])) == 0) {
            ++pos;
        }
        return std::string{header.substr(start, pos - start)};
    }
    return {};
}

struct SimpleHttpResponse {
    long status = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    CURLcode curl_code = CURLE_OK;
    std::string curl_error;
};

struct SimpleHttpContext {
    SimpleHttpResponse* response = nullptr;
    bool too_large = false;
};

std::size_t simple_http_write(char* data, std::size_t size, std::size_t count, void* user) {
    auto* context = static_cast<SimpleHttpContext*>(user);
    const std::size_t total = size * count;
    if (context->response->body.size() + total > kMaxOAuthResponseBytes) {
        context->too_large = true;
        return 0;
    }
    context->response->body.append(data, total);
    return total;
}

std::size_t simple_http_header(char* data, std::size_t size, std::size_t count, void* user) {
    auto* context = static_cast<SimpleHttpContext*>(user);
    const std::size_t total = size * count;
    const std::string_view line(data, total);
    if (line.rfind("HTTP/", 0) == 0) {
        const std::size_t space = line.find(' ');
        if (space != std::string_view::npos) {
            context->response->status = std::atol(std::string{line.substr(space + 1)}.c_str());
        }
        return total;
    }
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
        context->response->headers.emplace_back(
            lower_copy(trim_copy(line.substr(0, colon))),
            trim_copy(line.substr(colon + 1)));
    }
    return total;
}

SimpleHttpResponse http_request(
    const std::string& url,
    std::string_view method,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body,
    long timeout_ms = 20'000) {
    ensure_curl_global_init();
    SimpleHttpResponse response;
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        response.curl_code = CURLE_FAILED_INIT;
        response.curl_error = "curl initialization failed";
        return response;
    }
    SimpleHttpContext context;
    context.response = &response;
    curl_slist* header_list = nullptr;
    for (const auto& [name, value] : headers) {
        header_list = curl_slist_append(header_list, (name + ": " + value).c_str());
    }
    header_list = curl_slist_append(header_list, "Expect:");
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    char curl_error_buffer[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error_buffer);
    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        const char* payload = body.empty() ? "" : body.data();
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    } else if (method == "GET") {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    } else {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, std::string{method}.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, simple_http_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &context);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, simple_http_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &context);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, std::min(timeout_ms, 15'000L));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 0L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    response.curl_code = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    response.status = status;
    if (response.curl_code != CURLE_OK) {
        response.curl_error = curl_easy_strerror(response.curl_code);
        if (curl_error_buffer[0] != '\0') {
            response.curl_error += ": ";
            response.curl_error += curl_error_buffer;
        }
    }
    if (context.too_large) {
        response.curl_code = CURLE_WRITE_ERROR;
        response.curl_error = "response too large";
    }
    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);
    return response;
}

std::string oauth_error_from_body(const std::string& body) {
    try {
        const json parsed = json::parse(body);
        if (parsed.is_object()) {
            const std::string error = parsed.value("error", std::string{});
            const std::string description = parsed.value("error_description", std::string{});
            if (!error.empty() || !description.empty()) {
                std::string text;
                if (!error.empty()) {
                    text += error;
                }
                if (!description.empty()) {
                    if (!text.empty()) {
                        text += ": ";
                    }
                    text += description;
                }
                return bound_mcp_reason(text);
            }
        }
    } catch (const std::exception&) {
    }
    return bound_mcp_reason(body.substr(0, 200));
}

bool fetch_json_object(const std::string& url, json& out, std::string& error,
                       SimpleHttpResponse* raw_response = nullptr) {
    SimpleHttpResponse response = http_request(
        url, "GET", {{"Accept", "application/json"}}, "");
    if (raw_response != nullptr) {
        *raw_response = response;
    }
    if (response.curl_code != CURLE_OK) {
        error = "cannot fetch " + url + ": " + response.curl_error;
        return false;
    }
    if (response.status < 200 || response.status >= 300) {
        error = "fetch " + url + " returned http " + std::to_string(response.status);
        return false;
    }
    try {
        out = json::parse(response.body);
    } catch (const std::exception&) {
        error = "invalid JSON from " + url;
        return false;
    }
    if (!out.is_object()) {
        error = "metadata from " + url + " is not a JSON object";
        return false;
    }
    return true;
}

struct ProtectedResourceMetadata {
    std::string resource;
    std::vector<std::string> authorization_servers;
    std::vector<std::string> scopes_supported;
};

struct AuthorizationServerMetadata {
    std::string issuer;
    std::string authorization_endpoint;
    std::string token_endpoint;
    std::string registration_endpoint;
    std::vector<std::string> scopes_supported;
    std::vector<std::string> token_endpoint_auth_methods_supported;
};

std::vector<std::string> json_string_array(const json& object, std::string_view key) {
    std::vector<std::string> values;
    if (!object.is_object()) {
        return values;
    }
    const auto found = object.find(std::string{key});
    if (found == object.end() || !found->is_array()) {
        return values;
    }
    for (const json& entry : *found) {
        if (entry.is_string()) {
            values.push_back(entry.get<std::string>());
        }
    }
    return values;
}

bool fetch_protected_resource_metadata(
    const std::string& server_url,
    const std::string& www_authenticate,
    ProtectedResourceMetadata& metadata,
    std::string& error) {
    ParsedUrl parsed;
    if (!parse_http_url(server_url, parsed)) {
        error = "invalid MCP server URL";
        return false;
    }
    std::vector<std::string> candidates;
    append_unique(candidates, www_auth_param(www_authenticate, "resource_metadata"));
    append_unique(candidates,
                  well_known_url(parsed, "/.well-known/oauth-protected-resource", true));
    append_unique(candidates,
                  well_known_url(parsed, "/.well-known/oauth-protected-resource", false));
    std::string last_error;
    for (const std::string& candidate : candidates) {
        if (!is_secure_url(candidate)) {
            last_error = "insecure protected-resource metadata URL";
            continue;
        }
        json document;
        if (!fetch_json_object(candidate, document, last_error)) {
            continue;
        }
        ProtectedResourceMetadata result;
        result.resource = document.value("resource", std::string{});
        result.authorization_servers =
            json_string_array(document, "authorization_servers");
        result.scopes_supported = json_string_array(document, "scopes_supported");
        if (!result.resource.empty() && !same_url(result.resource, server_url)) {
            last_error = "protected-resource metadata resource does not match server URL";
            continue;
        }
        if (result.authorization_servers.empty()) {
            last_error = "protected-resource metadata lists no authorization servers";
            continue;
        }
        metadata = std::move(result);
        return true;
    }
    error = last_error.empty() ? "no protected-resource metadata found" : last_error;
    return false;
}

bool fetch_authorization_server_metadata(
    const std::string& configured_metadata_url,
    const std::string& issuer,
    AuthorizationServerMetadata& metadata,
    std::string& error) {
    std::vector<std::string> candidates;
    append_unique(candidates, configured_metadata_url);
    ParsedUrl parsed;
    if (parse_http_url(issuer, parsed)) {
        append_unique(candidates,
                      well_known_url(parsed, "/.well-known/oauth-authorization-server", true));
        if (parsed.path != "/") {
            append_unique(candidates, strip_trailing_slash(issuer) +
                                          "/.well-known/openid-configuration");
        }
        append_unique(candidates,
                      well_known_url(parsed, "/.well-known/openid-configuration", true));
        append_unique(candidates,
                      well_known_url(parsed, "/.well-known/oauth-authorization-server", false));
        append_unique(candidates,
                      well_known_url(parsed, "/.well-known/openid-configuration", false));
    }
    std::string last_error;
    for (const std::string& candidate : candidates) {
        if (!is_secure_url(candidate)) {
            last_error = "insecure authorization-server metadata URL";
            continue;
        }
        json document;
        if (!fetch_json_object(candidate, document, last_error)) {
            continue;
        }
        AuthorizationServerMetadata result;
        result.issuer = document.value("issuer", std::string{});
        result.authorization_endpoint =
            document.value("authorization_endpoint", std::string{});
        result.token_endpoint = document.value("token_endpoint", std::string{});
        result.registration_endpoint = document.value("registration_endpoint", std::string{});
        result.scopes_supported = json_string_array(document, "scopes_supported");
        result.token_endpoint_auth_methods_supported =
            json_string_array(document, "token_endpoint_auth_methods_supported");
        if (result.authorization_endpoint.empty() || result.token_endpoint.empty()) {
            last_error = "authorization-server metadata is missing endpoints";
            continue;
        }
        if (!is_secure_url(result.authorization_endpoint) ||
            !is_secure_url(result.token_endpoint)) {
            last_error = "authorization-server metadata contains an insecure endpoint";
            continue;
        }
        if (!result.registration_endpoint.empty() &&
            !is_secure_url(result.registration_endpoint)) {
            last_error = "authorization-server metadata contains an insecure registration endpoint";
            continue;
        }
        metadata = std::move(result);
        return true;
    }
    error = last_error.empty() ? "no authorization-server metadata found" : last_error;
    return false;
}

std::string choose_auth_method(const std::string& secret,
                               const std::vector<std::string>& supported,
                               const std::string& requested) {
    if (!requested.empty()) {
        return requested;
    }
    if (secret.empty()) {
        return contains_string(supported, "none") || supported.empty() ? "none"
                                                                         : supported.front();
    }
    if (supported.empty()) {
        return "client_secret_basic";
    }
    if (contains_string(supported, "client_secret_basic")) {
        return "client_secret_basic";
    }
    if (contains_string(supported, "client_secret_post")) {
        return "client_secret_post";
    }
    return supported.front();
}

bool resolve_client_secret(const McpOAuthConfig& oauth, const std::string& stored_secret,
                           std::string& out, std::string* error) {
    if (!oauth.client_secret_env.empty()) {
        const char* value = std::getenv(oauth.client_secret_env.c_str());
        if (value == nullptr) {
            if (error != nullptr) {
                *error = "missing environment variable: " + oauth.client_secret_env;
            }
            return false;
        }
        out = value;
        return true;
    }
    if (!oauth.client_secret.empty()) {
        try {
            const auto resolved = resolve_mcp_env({"client_secret=" + oauth.client_secret});
            out = resolved.empty() ? std::string{} : resolved.front().second;
        } catch (const McpError& err) {
            if (error != nullptr) {
                *error = err.what();
            }
            return false;
        }
        return true;
    }
    out = stored_secret;
    return true;
}

struct DynamicClient {
    std::string client_id;
    std::string client_secret;
    std::string auth_method;
};

DynamicClient register_dynamic_client(
    const std::string& registration_endpoint,
    const std::string& redirect_uri,
    const std::string& scope,
    const std::string& preferred_auth_method,
    const std::vector<std::string>& supported_methods) {
    json body = {
        {"client_name", "ymh"},
        {"redirect_uris", json::array({redirect_uri})},
        {"grant_types", json::array({"authorization_code", "refresh_token"})},
        {"response_types", json::array({"code"})},
        {"software_id", "ymh"},
        {"software_version", YMH_VERSION},
    };
    std::string requested_method = preferred_auth_method;
    if (requested_method.empty()) {
        requested_method = choose_auth_method("", supported_methods, "");
        if (requested_method.empty()) {
            requested_method = "none";
        }
    }
    body["token_endpoint_auth_method"] = requested_method;
    if (!scope.empty()) {
        body["scope"] = scope;
    }
    SimpleHttpResponse response = http_request(
        registration_endpoint, "POST",
        {{"Content-Type", "application/json"}, {"Accept", "application/json"}}, body.dump());
    if (response.curl_code != CURLE_OK) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth client registration failed: " + response.curl_error);
    }
    if (response.status < 200 || response.status >= 300) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth client registration returned http " +
                       std::to_string(response.status) + ": " +
                       oauth_error_from_body(response.body));
    }
    json document;
    try {
        document = json::parse(response.body);
    } catch (const std::exception&) {
        oauth_fail(McpErrorCode::ServerError, "oauth client registration returned invalid JSON");
    }
    if (!document.is_object()) {
        oauth_fail(McpErrorCode::ServerError, "oauth client registration returned invalid JSON");
    }
    DynamicClient client;
    client.client_id = document.value("client_id", std::string{});
    client.client_secret = document.value("client_secret", std::string{});
    client.auth_method = document.value("token_endpoint_auth_method", std::string{});
    if (client.client_id.empty()) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth client registration response has no client_id");
    }
    client.auth_method = choose_auth_method(client.client_secret, supported_methods,
                                            client.auth_method);
    return client;
}

McpOAuthTokens parse_token_response(const json& document, std::chrono::system_clock::time_point now) {
    if (!document.is_object()) {
        oauth_fail(McpErrorCode::ServerError, "oauth token response is not a JSON object");
    }
    McpOAuthTokens tokens;
    tokens.access_token = document.value("access_token", std::string{});
    tokens.refresh_token = document.value("refresh_token", std::string{});
    tokens.token_type = document.value("token_type", std::string{"Bearer"});
    tokens.scope = document.value("scope", std::string{});
    if (const auto found = document.find("expires_in");
        found != document.end() && found->is_number()) {
        const double seconds = found->get<double>();
        if (seconds > 0) {
            tokens.expires_at =
                now + std::chrono::seconds{static_cast<std::int64_t>(seconds)};
        }
    }
    if (tokens.access_token.empty()) {
        oauth_fail(McpErrorCode::ServerError, "oauth token response has no access_token");
    }
    return tokens;
}

McpOAuthTokens request_token(
    const std::string& token_endpoint,
    const std::string& client_id,
    const std::string& client_secret,
    const std::string& auth_method,
    const std::vector<std::pair<std::string, std::string>>& fields) {
    std::vector<std::pair<std::string, std::string>> form = fields;
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Accept", "application/json"},
    };
    if (auth_method == "client_secret_basic" && !client_id.empty()) {
        const std::string credentials =
            url_encode(client_id) + ":" + url_encode(client_secret);
        headers.emplace_back("Authorization",
                             "Basic " + base64_encode(credentials, false, true));
    } else {
        if (!client_id.empty()) {
            form.emplace_back("client_id", client_id);
        }
        if (!client_secret.empty()) {
            form.emplace_back("client_secret", client_secret);
        }
    }
    SimpleHttpResponse response =
        http_request(token_endpoint, "POST", headers, form_encode_pairs(form));
    if (response.curl_code != CURLE_OK) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth token request failed: " + response.curl_error);
    }
    if (response.status < 200 || response.status >= 300) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth token endpoint returned http " + std::to_string(response.status) +
                       ": " + oauth_error_from_body(response.body));
    }
    json document;
    try {
        document = json::parse(response.body);
    } catch (const std::exception&) {
        oauth_fail(McpErrorCode::ServerError, "oauth token endpoint returned invalid JSON");
    }
    return parse_token_response(document, std::chrono::system_clock::now());
}

class CallbackListener {
public:
    explicit CallbackListener(std::uint16_t desired_port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) {
            oauth_fail(McpErrorCode::Internal, "cannot create oauth callback socket");
        }
        int enable = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(desired_port);
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            const std::string reason = std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            oauth_fail(McpErrorCode::ConfigInvalid,
                       "cannot bind oauth callback port " + std::to_string(desired_port) +
                           ": " + reason);
        }
        if (::listen(fd_, 4) != 0) {
            const std::string reason = std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            oauth_fail(McpErrorCode::Internal, "cannot listen for oauth callback: " + reason);
        }
        socklen_t length = sizeof(address);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
            port_ = ntohs(address.sin_port);
        }
    }

    ~CallbackListener() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    CallbackListener(const CallbackListener&) = delete;
    CallbackListener& operator=(const CallbackListener&) = delete;

    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
    int           fd_ = -1;
    std::uint16_t port_ = 0;
};

void open_browser(const std::string& url) {
    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if ((display == nullptr || *display == '\0') &&
        (wayland == nullptr || *wayland == '\0')) {
        return;
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
        }
        ::execlp("xdg-open", "xdg-open", url.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    if (pid > 0) {
        int status = 0;
        (void)::waitpid(pid, &status, 0);
    }
}

struct AuthCallbackResult {
    std::string code;
    std::string error;
    std::string error_description;
};

void send_callback_http(int client_fd, int status, std::string_view reason,
                        const std::string& body) {
    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + std::string{reason} +
                           "\r\nContent-Type: text/html; charset=utf-8\r\n"
                           "Content-Length: " +
                           std::to_string(body.size()) +
                           "\r\nConnection: close\r\n\r\n" + body;
    (void)::send(client_fd, response.data(), response.size(), 0);
}

AuthCallbackResult result_from_query(
    const std::vector<std::pair<std::string, std::string>>& params,
    const std::string& expected_state) {
    AuthCallbackResult result;
    if (const auto error = query_param(params, "error"); error.has_value()) {
        result.error = *error;
        if (const auto description = query_param(params, "error_description");
            description.has_value()) {
            result.error_description = *description;
        }
        return result;
    }
    if (const auto state = query_param(params, "state");
        state.has_value() && !expected_state.empty() && *state != expected_state) {
        result.error = "state_mismatch";
        result.error_description = "oauth callback state did not match";
        return result;
    }
    if (const auto code = query_param(params, "code"); code.has_value()) {
        result.code = *code;
        return result;
    }
    result.error = "missing_code";
    result.error_description = "oauth callback had no authorization code";
    return result;
}

AuthCallbackResult wait_for_callback(int listen_fd, const std::string& expected_state,
                                     const McpOAuthLoginOptions& options) {
    std::ostream& err = options.err != nullptr ? *options.err : std::cerr;
    const auto deadline =
        std::chrono::steady_clock::now() + options.callback_timeout;
    std::istream* input = options.in != nullptr ? options.in : &std::cin;
    bool poll_stdin = ::isatty(STDIN_FILENO) != 0;
    if (poll_stdin && !options.no_browser) {
        err << "ymh: opening the authorization URL in your browser; you can also paste the "
               "redirect URL here\n";
    }
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            oauth_fail(McpErrorCode::ServerError,
                       "oauth login timed out waiting for the browser callback");
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int timeout_ms = static_cast<int>(std::min<std::int64_t>(remaining, 500));
        std::array<pollfd, 2> fds{};
        fds[0].fd = listen_fd;
        fds[0].events = POLLIN;
        nfds_t count = 1;
        if (poll_stdin) {
            fds[1].fd = STDIN_FILENO;
            fds[1].events = POLLIN;
            count = 2;
        }
        const int ready = ::poll(fds.data(), count, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            oauth_fail(McpErrorCode::ServerError, "oauth callback poll failed");
        }
        if (ready == 0) {
            continue;
        }
        if (poll_stdin && (fds[1].revents & (POLLIN | POLLHUP)) != 0) {
            std::string line;
            if (!std::getline(*input, line)) {
                poll_stdin = false;
            } else {
                line = trim_copy(line);
                const std::size_t question = line.find('?');
                if (question != std::string::npos) {
                    std::string query = line.substr(question + 1);
                    const std::size_t fragment = query.find('#');
                    if (fragment != std::string::npos) {
                        query.resize(fragment);
                    }
                    AuthCallbackResult result =
                        result_from_query(parse_query_string(query), expected_state);
                    if (result.error.empty()) {
                        return result;
                    }
                    err << "ymh: " << result.error;
                    if (!result.error_description.empty()) {
                        err << ": " << result.error_description;
                    }
                    err << "\n";
                } else if (!line.empty()) {
                    err << "ymh: paste the full redirect URL from the browser address bar\n";
                }
            }
        }
        if ((fds[0].revents & POLLIN) != 0) {
            const int client = ::accept(listen_fd, nullptr, nullptr);
            if (client < 0) {
                continue;
            }
            std::array<char, 8192> buffer{};
            const ssize_t count_bytes = ::recv(client, buffer.data(), buffer.size() - 1, 0);
            std::string request;
            if (count_bytes > 0) {
                request.assign(buffer.data(), static_cast<std::size_t>(count_bytes));
            }
            const std::size_t line_end = request.find("\r\n");
            const std::string first_line = request.substr(0, line_end);
            const std::size_t first_space = first_line.find(' ');
            const std::size_t second_space =
                first_space == std::string::npos ? std::string::npos
                                                 : first_line.find(' ', first_space + 1);
            const std::string target =
                first_space == std::string::npos
                    ? std::string{}
                    : first_line.substr(first_space + 1,
                                        second_space == std::string::npos
                                            ? std::string::npos
                                            : second_space - first_space - 1);
            const std::size_t question = target.find('?');
            const std::string path =
                question == std::string::npos ? target : target.substr(0, question);
            if (path != "/callback") {
                send_callback_http(client, 404, "Not Found", "Not found");
                ::close(client);
                continue;
            }
            AuthCallbackResult result = result_from_query(
                parse_query_string(question == std::string::npos
                                       ? std::string_view{}
                                       : std::string_view{target}.substr(question + 1)),
                expected_state);
            if (result.error.empty()) {
                send_callback_http(client, 200, "OK",
                                   "<html><body><h1>ymh authentication complete</h1>"
                                   "<p>You can close this window and return to the terminal.</p>"
                                   "</body></html>");
                ::close(client);
                return result;
            }
            send_callback_http(client, 400, "Bad Request",
                               "ymh authentication failed: " +
                                   bound_mcp_reason(result.error));
            ::close(client);
            oauth_fail(McpErrorCode::ServerError,
                       "oauth callback failed: " + result.error +
                           (result.error_description.empty()
                                ? std::string{}
                                : ": " + result.error_description));
        }
    }
}

bool token_expired(const McpOAuthTokens& tokens) {
    if (tokens.expires_at == std::chrono::system_clock::time_point{}) {
        return false;
    }
    return std::chrono::system_clock::now() + std::chrono::seconds{60} >= tokens.expires_at;
}

json credentials_to_json(const McpOAuthCredentials& credentials) {
    json object = {
        {"server_url", credentials.server_url},
        {"resource", credentials.resource},
        {"issuer", credentials.issuer},
        {"client_id", credentials.client_id},
        {"client_secret", credentials.client_secret},
        {"authorization_endpoint", credentials.authorization_endpoint},
        {"token_endpoint", credentials.token_endpoint},
        {"registration_endpoint", credentials.registration_endpoint},
        {"redirect_uri", credentials.redirect_uri},
        {"token_endpoint_auth_method", credentials.token_endpoint_auth_method},
        {"scope", credentials.scope},
        {"tokens",
         {{"access_token", credentials.tokens.access_token},
          {"refresh_token", credentials.tokens.refresh_token},
          {"token_type", credentials.tokens.token_type},
          {"scope", credentials.tokens.scope}}},
    };
    const auto expiry = std::chrono::duration_cast<std::chrono::seconds>(
                            credentials.tokens.expires_at.time_since_epoch())
                            .count();
    object["tokens"]["expires_at"] = expiry > 0 ? expiry : 0;
    return object;
}

std::optional<McpOAuthCredentials> credentials_from_json(const json& object) {
    if (!object.is_object()) {
        return std::nullopt;
    }
    McpOAuthCredentials credentials;
    credentials.server_url = object.value("server_url", std::string{});
    credentials.resource = object.value("resource", std::string{});
    credentials.issuer = object.value("issuer", std::string{});
    credentials.client_id = object.value("client_id", std::string{});
    credentials.client_secret = object.value("client_secret", std::string{});
    credentials.authorization_endpoint =
        object.value("authorization_endpoint", std::string{});
    credentials.token_endpoint = object.value("token_endpoint", std::string{});
    credentials.registration_endpoint = object.value("registration_endpoint", std::string{});
    credentials.redirect_uri = object.value("redirect_uri", std::string{});
    credentials.token_endpoint_auth_method =
        object.value("token_endpoint_auth_method", std::string{});
    credentials.scope = object.value("scope", std::string{});
    if (const auto found = object.find("tokens"); found != object.end() && found->is_object()) {
        credentials.tokens.access_token =
            found->value("access_token", std::string{});
        credentials.tokens.refresh_token =
            found->value("refresh_token", std::string{});
        credentials.tokens.token_type =
            found->value("token_type", std::string{"Bearer"});
        credentials.tokens.scope = found->value("scope", std::string{});
        if (const auto expiry = found->find("expires_at");
            expiry != found->end() && expiry->is_number_integer()) {
            const std::int64_t seconds = expiry->get<std::int64_t>();
            if (seconds > 0) {
                credentials.tokens.expires_at =
                    std::chrono::system_clock::time_point{std::chrono::seconds{seconds}};
            }
        }
    }
    return credentials;
}

bool read_store_document(const std::filesystem::path& path, json& document,
                         std::string* error) {
    document = json{{"version", 1}, {"servers", json::object()}};
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return true;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error != nullptr) {
            *error = "cannot read oauth credentials file";
        }
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    try {
        json parsed = json::parse(buffer.str());
        if (!parsed.is_object() || !parsed.contains("servers") ||
            !parsed["servers"].is_object()) {
            if (error != nullptr) {
                *error = "oauth credentials file has an invalid shape";
            }
            return false;
        }
        document = std::move(parsed);
    } catch (const std::exception&) {
        if (error != nullptr) {
            *error = "oauth credentials file is not valid JSON";
        }
        return false;
    }
    return true;
}

bool write_store_document(const std::filesystem::path& path, const json& document,
                          std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        if (error != nullptr) {
            *error = "cannot create oauth credentials directory";
        }
        return false;
    }
    const std::string body = document.dump(2) + "\n";
    const std::string temp =
        path.string() + ".tmp." + std::to_string(::getpid()) + "." +
        random_token(6);
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (error != nullptr) {
            *error = "cannot create oauth credentials temp file";
        }
        return false;
    }
    bool ok = true;
    std::size_t written = 0;
    while (written < body.size()) {
        const ssize_t count = ::write(fd, body.data() + written, body.size() - written);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        written += static_cast<std::size_t>(count);
    }
    if (ok && ::fsync(fd) != 0) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)::unlink(temp.c_str());
        if (error != nullptr) {
            *error = "cannot write oauth credentials file";
        }
        return false;
    }
    if (::rename(temp.c_str(), path.c_str()) != 0) {
        (void)::unlink(temp.c_str());
        if (error != nullptr) {
            *error = "cannot install oauth credentials file";
        }
        return false;
    }
    return true;
}

bool refresh_credentials(const McpServerConfig& server, const McpOAuthStore& store,
                         McpOAuthCredentials credentials, std::string* error,
                         std::string* new_access_token) {
    if (credentials.tokens.refresh_token.empty()) {
        if (error != nullptr) {
            *error = "no stored refresh token";
        }
        return false;
    }
    std::string secret;
    std::string secret_error;
    if (!resolve_client_secret(server.oauth, credentials.client_secret, secret, &secret_error)) {
        if (error != nullptr) {
            *error = secret_error;
        }
        return false;
    }
    std::string method = credentials.token_endpoint_auth_method;
    if (method.empty() || (method == "none" && !secret.empty())) {
        method = choose_auth_method(secret, {}, "");
    }
    std::vector<std::pair<std::string, std::string>> fields = {
        {"grant_type", "refresh_token"},
        {"refresh_token", credentials.tokens.refresh_token},
    };
    if (!credentials.resource.empty()) {
        fields.emplace_back("resource", credentials.resource);
    }
    if (!credentials.scope.empty()) {
        fields.emplace_back("scope", credentials.scope);
    }
    try {
        McpOAuthTokens refreshed = request_token(
            credentials.token_endpoint, credentials.client_id, secret, method, fields);
        const std::string previous_refresh = credentials.tokens.refresh_token;
        if (refreshed.refresh_token.empty()) {
            refreshed.refresh_token = previous_refresh;
        }
        if (refreshed.scope.empty()) {
            refreshed.scope = credentials.tokens.scope;
        }
        credentials.tokens = std::move(refreshed);
        std::string save_error;
        if (!store.save(server.id.value, credentials, &save_error)) {
            if (error != nullptr) {
                *error = save_error;
            }
            return false;
        }
        if (new_access_token != nullptr) {
            *new_access_token = credentials.tokens.access_token;
        }
        return true;
    } catch (const McpError& failure) {
        const std::string message = failure.what();
        if (message.find("invalid_grant") != std::string::npos ||
            message.find("invalid_token") != std::string::npos) {
            credentials.tokens.access_token.clear();
            credentials.tokens.refresh_token.clear();
            credentials.tokens.expires_at = {};
            (void)store.save(server.id.value, credentials);
        }
        if (error != nullptr) {
            *error = message;
        }
        return false;
    }
}

} // namespace

std::filesystem::path default_mcp_oauth_store_path() {
    if (const char* override_path = std::getenv("YMH_MCP_OAUTH_STORE");
        override_path != nullptr && *override_path != '\0') {
        return std::filesystem::path{override_path};
    }
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0') {
        return std::filesystem::path{xdg} / "ymh" / "mcp-oauth.json";
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        return std::filesystem::path{home} / ".config" / "ymh" / "mcp-oauth.json";
    }
    return std::filesystem::path{".config"} / "ymh" / "mcp-oauth.json";
}

McpOAuthStore::McpOAuthStore(std::filesystem::path path)
    : path_(std::move(path)) {}

std::optional<McpOAuthCredentials> McpOAuthStore::load(std::string_view server_id) const {
    json document;
    std::string error;
    if (!read_store_document(path_, document, &error)) {
        return std::nullopt;
    }
    const auto servers = document.find("servers");
    if (servers == document.end() || !servers->is_object()) {
        return std::nullopt;
    }
    const auto found = servers->find(std::string{server_id});
    if (found == servers->end()) {
        return std::nullopt;
    }
    return credentials_from_json(*found);
}

bool McpOAuthStore::save(std::string_view server_id,
                         const McpOAuthCredentials& credentials,
                         std::string* error) const {
    json document;
    if (!read_store_document(path_, document, error)) {
        return false;
    }
    document["version"] = 1;
    document["servers"][std::string{server_id}] = credentials_to_json(credentials);
    return write_store_document(path_, document, error);
}

bool McpOAuthStore::remove(std::string_view server_id, std::string* error) const {
    json document;
    if (!read_store_document(path_, document, error)) {
        return false;
    }
    const auto servers = document.find("servers");
    if (servers != document.end() && servers->is_object()) {
        const std::size_t erased = servers->erase(std::string{server_id});
        if (erased == 0) {
            return true;
        }
    }
    return write_store_document(path_, document, error);
}

McpOAuthCredentials mcp_oauth_login(const McpOAuthLoginOptions& options) {
    if (options.server_id.empty()) {
        oauth_fail(McpErrorCode::ConfigInvalid, "mcp login requires a server id");
    }
    if (!is_secure_url(options.server_url)) {
        oauth_fail(McpErrorCode::ConfigInvalid,
                   "oauth login requires an https URL (or loopback for local development)");
    }
    std::ostream& out = options.out != nullptr ? *options.out : std::cout;
    std::ostream& err = options.err != nullptr ? *options.err : std::cerr;
    ParsedUrl server_parsed;
    if (!parse_http_url(options.server_url, server_parsed)) {
        oauth_fail(McpErrorCode::ConfigInvalid, "invalid MCP server URL");
    }

    // Probe the MCP endpoint once to read its WWW-Authenticate challenge.
    const json probe_body = {
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "initialize"},
        {"params",
         {{"protocolVersion", "2025-06-18"},
          {"capabilities", json::object()},
          {"clientInfo", {{"name", "ymh"}, {"version", YMH_VERSION}}}}},
    };
    SimpleHttpResponse probe = http_request(
        options.server_url, "POST",
        {{"Content-Type", "application/json"},
         {"Accept", "application/json, text/event-stream"}},
        probe_body.dump());
    if (probe.curl_code != CURLE_OK) {
        oauth_fail(McpErrorCode::ServerError,
                   "cannot reach MCP server for oauth discovery: " + probe.curl_error);
    }
    const std::string www_authenticate = find_header_value(probe.headers, "www-authenticate");
    const std::string www_scope = www_auth_param(www_authenticate, "scope");

    ProtectedResourceMetadata prm;
    std::string prm_error;
    const bool has_prm = fetch_protected_resource_metadata(
        options.server_url, www_authenticate, prm, prm_error);
    if (!has_prm && prm_error.find("insecure") != std::string::npos) {
        oauth_fail(McpErrorCode::ConfigInvalid, "oauth discovery failed: " + prm_error);
    }

    std::string issuer;
    if (!prm.authorization_servers.empty()) {
        issuer = prm.authorization_servers.front();
    } else {
        issuer = server_parsed.origin();
    }
    if (!is_secure_url(issuer)) {
        oauth_fail(McpErrorCode::ConfigInvalid,
                   "oauth authorization server must use https");
    }

    AuthorizationServerMetadata as_metadata;
    std::string as_error;
    if (!fetch_authorization_server_metadata(options.oauth.auth_server_metadata_url, issuer,
                                              as_metadata, as_error)) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth discovery failed: " + as_error +
                       (has_prm ? std::string{} : " (" + prm_error + ")"));
    }
    const std::string resource = !prm.resource.empty() ? prm.resource : options.server_url;

    std::string scope = options.oauth.scopes;
    if (scope.empty() && !www_scope.empty()) {
        scope = www_scope;
    }
    if (scope.empty() && !prm.scopes_supported.empty()) {
        scope = join_strings(prm.scopes_supported, " ");
    }
    if (scope.empty() && !options.oauth.auth_server_metadata_url.empty() &&
        !as_metadata.scopes_supported.empty()) {
        scope = join_strings(as_metadata.scopes_supported, " ");
    }
    if (!scope.empty() && contains_string(as_metadata.scopes_supported, "offline_access")) {
        std::istringstream scopes(scope);
        std::string item;
        bool has_offline = false;
        while (scopes >> item) {
            if (item == "offline_access") {
                has_offline = true;
            }
        }
        if (!has_offline) {
            if (!scope.empty()) {
                scope.push_back(' ');
            }
            scope += "offline_access";
        }
    }

    CallbackListener listener(options.oauth.callback_port);
    const std::string redirect_uri =
        "http://localhost:" + std::to_string(listener.port()) + "/callback";

    std::string client_id = options.oauth.client_id;
    std::string client_secret;
    std::string secret_error;
    if (!resolve_client_secret(options.oauth, "", client_secret, &secret_error)) {
        oauth_fail(McpErrorCode::ConfigInvalid, secret_error);
    }
    std::string auth_method;
    if (client_id.empty()) {
        if (as_metadata.registration_endpoint.empty()) {
            oauth_fail(McpErrorCode::ConfigInvalid,
                       "oauth server requires a clientId (no dynamic client registration "
                       "endpoint advertised)");
        }
        DynamicClient registered = register_dynamic_client(
            as_metadata.registration_endpoint, redirect_uri, scope, "",
            as_metadata.token_endpoint_auth_methods_supported);
        client_id = std::move(registered.client_id);
        client_secret = std::move(registered.client_secret);
        auth_method = std::move(registered.auth_method);
    } else {
        auth_method = choose_auth_method(
            client_secret, as_metadata.token_endpoint_auth_methods_supported, "");
    }

    const std::string code_verifier = random_token(32);
    const std::string code_challenge = pkce_challenge(code_verifier);
    const std::string state = random_token(16);

    std::vector<std::pair<std::string, std::string>> auth_query = {
        {"response_type", "code"},
        {"client_id", client_id},
        {"redirect_uri", redirect_uri},
        {"code_challenge", code_challenge},
        {"code_challenge_method", "S256"},
        {"state", state},
    };
    if (!scope.empty()) {
        auth_query.emplace_back("scope", scope);
    }
    if (!resource.empty()) {
        auth_query.emplace_back("resource", resource);
    }
    std::string auth_url = as_metadata.authorization_endpoint;
    auth_url += auth_url.find('?') == std::string::npos ? "?" : "&";
    auth_url += form_encode_pairs(auth_query);

    if (options.on_authorization_url) {
        options.on_authorization_url(auth_url);
    } else {
        out << "ymh: authorize MCP server '" << options.server_id
            << "' by opening this URL:\n\n" << auth_url << "\n\n";
        out.flush();
        if (!options.no_browser) {
            open_browser(auth_url);
        }
    }

    const AuthCallbackResult callback = wait_for_callback(listener.fd(), state, options);
    if (!callback.error.empty()) {
        oauth_fail(McpErrorCode::ServerError,
                   "oauth login failed: " + callback.error +
                       (callback.error_description.empty()
                            ? std::string{}
                            : ": " + callback.error_description));
    }

    std::vector<std::pair<std::string, std::string>> token_fields = {
        {"grant_type", "authorization_code"},
        {"code", callback.code},
        {"redirect_uri", redirect_uri},
        {"code_verifier", code_verifier},
    };
    if (!resource.empty()) {
        token_fields.emplace_back("resource", resource);
    }
    McpOAuthTokens tokens =
        request_token(as_metadata.token_endpoint, client_id, client_secret, auth_method,
                      token_fields);

    McpOAuthCredentials credentials;
    credentials.server_url = options.server_url;
    credentials.resource = resource;
    credentials.issuer = as_metadata.issuer.empty() ? issuer : as_metadata.issuer;
    credentials.client_id = client_id;
    // Dynamic-registration secrets must survive refresh; configured secrets are
    // resolved again from config/env on every refresh instead of being copied
    // into the credential file.
    if (options.oauth.client_id.empty() && options.oauth.client_secret.empty() &&
        options.oauth.client_secret_env.empty()) {
        credentials.client_secret = client_secret;
    }
    credentials.authorization_endpoint = as_metadata.authorization_endpoint;
    credentials.token_endpoint = as_metadata.token_endpoint;
    credentials.registration_endpoint = as_metadata.registration_endpoint;
    credentials.redirect_uri = redirect_uri;
    credentials.token_endpoint_auth_method = auth_method;
    credentials.scope = scope;
    credentials.tokens = tokens;
    McpOAuthStore store;
    std::string save_error;
    if (!store.save(options.server_id, credentials, &save_error)) {
        oauth_fail(McpErrorCode::Internal,
                   "cannot save oauth credentials: " + save_error);
    }
    err << "ymh: authenticated MCP server '" << options.server_id << "'\n";
    return credentials;
}

bool mcp_oauth_logout(std::string_view server_id, std::string* error) {
    McpOAuthStore store;
    return store.remove(server_id, error);
}

std::optional<std::string> mcp_oauth_ensure_access_token(
    const McpServerConfig& server, const McpOAuthStore& store, std::string* error) {
    const auto loaded = store.load(server.id.value);
    if (!loaded.has_value() || !same_url(loaded->server_url, server.url)) {
        if (error != nullptr) {
            *error = "no stored oauth credentials; run `ymh mcp login " +
                     server.id.value + "`";
        }
        return std::nullopt;
    }
    if (!loaded->tokens.access_token.empty() && !token_expired(loaded->tokens)) {
        return loaded->tokens.access_token;
    }
    if (!loaded->tokens.refresh_token.empty()) {
        std::string refresh_error;
        std::string token;
        if (refresh_credentials(server, store, *loaded, &refresh_error, &token)) {
            return token;
        }
        if (error != nullptr) {
            *error = "oauth token refresh failed: " + refresh_error +
                     "; run `ymh mcp login " + server.id.value + "`";
        }
        return std::nullopt;
    }
    if (!loaded->tokens.access_token.empty()) {
        return loaded->tokens.access_token;
    }
    if (error != nullptr) {
        *error = "oauth token expired; run `ymh mcp login " + server.id.value + "`";
    }
    return std::nullopt;
}

bool mcp_oauth_refresh_access_token(const McpServerConfig& server,
                                    const McpOAuthStore& store,
                                    std::string* error,
                                    std::string* new_access_token) {
    const auto loaded = store.load(server.id.value);
    if (!loaded.has_value() || !same_url(loaded->server_url, server.url)) {
        if (error != nullptr) {
            *error = "no stored oauth credentials";
        }
        return false;
    }
    return refresh_credentials(server, store, *loaded, error, new_access_token);
}

} // namespace ymh
