#include "ymh/mcp/mcp_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <memory>
#include <set>
#include <string>
#include <utility>

#include "ymh/config/config.hpp"
#include "ymh/core/thread_name.hpp"
#include "ymh/mcp/mcp_tool.hpp"
#include "ymh/mcp/schema_translation.hpp"

namespace ymh {
namespace {

std::string mcp_failure_reason(const McpError& error) {
    std::string text = error.what();
    const std::string code{to_string(error.code())};
    if (text.empty()) {
        text = "mcp failure: " + code;
    } else if (text.find(code) == std::string::npos) {
        text = code + ": " + text;
    }
    return bound_mcp_reason(text);
}

std::string mcp_failure_reason(const std::exception& error) {
    const std::string text = error.what();
    return bound_mcp_reason(text.empty() ? "mcp failure: unknown error" : text);
}

} // namespace

std::chrono::milliseconds compute_mcp_backoff(std::uint32_t attempt,
                                              const McpConfig& config,
                                              double jitter_roll) {
    const double initial = static_cast<double>(config.reconnect_initial_backoff.count());
    const double maximum = static_cast<double>(config.reconnect_max_backoff.count());
    const double capped = std::min(initial * std::pow(2.0, static_cast<double>(attempt)), maximum);
    const double roll = std::clamp(jitter_roll, 0.0, 1.0);
    const double factor = 1.0 - config.reconnect_jitter + 2.0 * config.reconnect_jitter * roll;
    return std::chrono::milliseconds{static_cast<std::int64_t>(capped * factor)};
}

std::string validate_mcp_server(const McpServerConfig& server, const McpConfig& config,
                                const ToolConfig& tools) {
    if (server.transport == McpTransportKind::HttpSse) {
        if (server.enabled && !config.allow_network_servers) {
            return "http_sse requires allow_network_servers";
        }
        if (server.url.empty()) {
            return "http_sse server '" + server.id.value + "' has no url";
        }
        if (server.url.rfind("http://", 0) != 0 && server.url.rfind("https://", 0) != 0) {
            return "http_sse server '" + server.id.value + "' url must start with http:// or https://";
        }
        try {
            (void)resolve_mcp_env(server.header_env);
        } catch (const McpError& error) {
            return "server '" + server.id.value + "': " + error.what();
        }
    } else {
        if (server.command.empty()) {
            return "stdio server '" + server.id.value + "' has no command";
        }
        try {
            (void)resolve_mcp_env(server.env);
        } catch (const McpError& error) {
            return "server '" + server.id.value + "': " + error.what();
        }
    }
    if (server.max_result_bytes > tools.tool_result_max_bytes) {
        return "server '" + server.id.value + "' max_result_bytes exceeds tool_result_max_bytes";
    }
    return {};
}

std::string validate_mcp_config(const McpConfig& config, const ToolConfig& tools) {
    std::set<std::string> ids;
    for (const McpServerConfig& server : config.servers) {
        if (!is_valid_mcp_server_id(server.id.value)) {
            return "invalid server id '" + server.id.value + "'";
        }
        if (!ids.insert(server.id.value).second) {
            return "duplicate server id '" + server.id.value + "'";
        }
        const std::string reason = validate_mcp_server(server, config, tools);
        if (!reason.empty()) {
            return reason;
        }
    }
    return {};
}

McpManager::McpManager(McpConfig               config,
                       const ToolConfig&       tools,
                       ExecutionEnvironment&   environment,
                       ResourceGovernor&       governor,
                       ToolRegistry&           registry,
                       EventBus&               bus,
                       Logger&                 logger,
                       McpClockReader          now)
    : config_(std::move(config)),
      tool_config_(tools),
      environment_(environment),
      governor_(governor),
      registry_(registry),
      bus_(bus),
      logger_(logger),
      now_(std::move(now)) {
    factory_ = [](const McpServerConfig& server, McpConfig& mcp_config,
                  ExecutionEnvironment& env, ResourceGovernor& gov, Logger& log) {
        if (server.transport == McpTransportKind::HttpSse) {
            return make_http_mcp_client(server, mcp_config, env, gov, log);
        }
        return make_stdio_mcp_client(server, mcp_config, env, gov, log);
    };
    validate();
    slots_.reserve(config_.servers.size());
    for (const McpServerConfig& server : config_.servers) {
        ServerSlot slot;
        slot.config = server;
        slots_.push_back(std::move(slot));
    }
    retry_thread_ = std::thread([this] { retryLoop(); });
}

McpManager::~McpManager() {
    bool already_shutdown = false;
    {
        const std::lock_guard lock(mutex_);
        already_shutdown = shutdown_;
    }
    if (!already_shutdown) {
        (void)shutdown(std::chrono::milliseconds{200}).get();
    }
}

void McpManager::validate() const {
    const std::string reason = validate_mcp_config(config_, tool_config_);
    if (!reason.empty()) {
        throw ConfigError("mcp: " + reason);
    }
}

std::size_t McpManager::effectiveResultBytes(const McpServerConfig& config) const {
    constexpr std::size_t kEnvelopeHeadroom = 256;
    const std::size_t cap = tool_config_.tool_result_max_bytes > kEnvelopeHeadroom
                                ? tool_config_.tool_result_max_bytes - kEnvelopeHeadroom
                                : tool_config_.tool_result_max_bytes;
    return std::min(config.max_result_bytes, cap);
}

std::unique_ptr<McpClient> McpManager::makeClient(
    const McpServerConfig& config,
    std::chrono::milliseconds handshake_timeout) {
    McpConfig client_config = config_;
    client_config.handshake_timeout = handshake_timeout;
    return factory_(config, client_config, environment_, governor_, logger_);
}

McpManager::ServerSlot* McpManager::findSlotLocked(const McpServerId& id) {
    for (ServerSlot& slot : slots_) {
        if (slot.config.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

Event McpManager::makeStatusEventLocked(const ServerSlot& slot, std::string reason) {
    payload::McpServerStatusChanged status;
    status.server = slot.config.id;
    status.state = slot.state;
    status.tool_count = slot.tool_count;
    status.reason = std::move(reason);

    Event event;
    event.id = EventId{"mcp-status-" + std::to_string(++status_sequence_)};
    event.session_id = SessionId{};
    event.timestamp = std::chrono::system_clock::now();
    event.type = EventType::McpServerStatusChanged;
    event.payload = status;
    return event;
}

Event McpManager::setStateLocked(ServerSlot& slot, McpServerState state, std::string reason) {
    slot.state = state;
    if (state == McpServerState::Failed) {
        slot.reconnect_attempt += 1;
        slot.next_backoff = compute_mcp_backoff(slot.reconnect_attempt, config_, 0.5);
        slot.retry_at     = now_() + slot.next_backoff;
    } else if (state == McpServerState::Ready || state == McpServerState::Degraded) {
        slot.reconnect_attempt = 0;
        slot.next_backoff      = std::chrono::milliseconds{0};
        slot.retry_at          = now_();
    }
    if (!reason.empty()) {
        slot.last_error = reason;
    }
    retry_cv_.notify_all();
    return makeStatusEventLocked(slot, std::move(reason));
}

Event McpManager::installToolsLocked(ServerSlot& slot, std::vector<McpToolInfo> tools,
                                     std::vector<McpResourceInfo> resources) {
    std::vector<std::unique_ptr<Tool>> built;
    std::vector<std::string>           skipped;
    std::set<std::string>              seen;
    const std::size_t                  result_bytes = effectiveResultBytes(slot.config);

    for (const McpToolInfo& info : tools) {
        if (info.remote_name.value.empty()) {
            skipped.push_back("<empty>");
            continue;
        }
        if (!mcp_tool_allowed(slot.config, info.remote_name.value)) {
            skipped.push_back(info.remote_name.value);
            continue;
        }
        std::vector<std::string> notes;
        std::expected<ToolSchema, McpErrorCode> translated = translate_mcp_schema(
            slot.config.id, info.remote_name, info.input_schema,
            tool_config_.tool_description_max_bytes, &notes);
        if (!translated.has_value()) {
            skipped.push_back(info.remote_name.value);
            continue;
        }
        if (!info.description.empty()) {
            translated->description = mcp_truncate_utf8(
                info.description, tool_config_.tool_description_max_bytes);
        }
        if (!seen.insert(translated->name.value).second) {
            skipped.push_back(info.remote_name.value);
            continue;
        }
        translated->destructive = info.destructive;
        built.push_back(std::make_unique<McpTool>(slot.client, slot.config,
                                                  std::move(*translated),
                                                  info.remote_name, result_bytes));
    }

    if (!resources.empty()) {
        std::string description =
            "Read a resource exposed by MCP server '" + slot.config.id.value +
            "'. Use this when a tool description or server instruction names a resource "
            "URI (for example skill://browse/SKILL.md). Available resources:";
        for (const McpResourceInfo& resource : resources) {
            description += "\n- " + resource.uri;
            if (!resource.name.empty() && resource.name != resource.uri) {
                description += " (" + resource.name + ")";
            }
            if (!resource.description.empty()) {
                description += ": " + resource.description;
            }
        }
        ToolSchema schema;
        schema.name.value = "mcp." + slot.config.id.value + ".read_resource";
        schema.version = ToolVersion{1, 0};
        schema.description = mcp_truncate_utf8(
            description, tool_config_.tool_description_max_bytes);
        schema.input_schema = nlohmann::json{
            {"type", "object"},
            {"properties",
             {{"uri",
               {{"type", "string"},
                {"description", "Resource URI from this tool's description."}}}}},
            {"required", nlohmann::json::array({"uri"})},
            {"additionalProperties", false},
        };
        if (seen.insert(schema.name.value).second) {
            built.push_back(std::make_unique<McpResourceTool>(
                slot.client, std::move(schema), result_bytes));
        }
    }

    if (!slot.scope.has_value()) {
        throw McpError{McpErrorCode::Internal, "no adapter scope"};
    }
    slot.scope->replace(std::move(built));
    slot.tool_count = slot.scope->size();
    slot.skipped_tools = std::move(skipped);
    return setStateLocked(slot, slot.tool_count == 0 ? McpServerState::Degraded
                                                     : McpServerState::Ready,
                          {});
}

Task<void> McpManager::start(CancellationToken cancel) {
    const McpClock::time_point deadline = now_() + config_.startup_deadline;
    std::size_t started = 0;
    const std::size_t slot_count = slots_.size();

    for (std::size_t index = 0; index < slot_count; ++index) {
        McpServerConfig config;
        bool cap_exhausted = false;
        bool cap_required = false;
        std::optional<Event> cap_event;
        {
            const std::lock_guard lock(mutex_);
            ServerSlot& slot = slots_[index];
            config = slot.config;
            if (!config_.enabled || !slot.config.enabled) {
                slot.state = McpServerState::Disabled;
                continue;
            }
            if (started >= config_.max_servers) {
                cap_exhausted = true;
                cap_required = slot.config.required;
                cap_event = setStateLocked(slot, McpServerState::Failed, "max_servers reached");
            } else {
                ++started;
            }
        }
        if (cap_exhausted) {
            if (cap_event.has_value()) {
                bus_.publish(std::move(*cap_event));
            }
            if (cap_required) {
                throw McpError{McpErrorCode::CapExhausted, "max_servers reached"};
            }
            continue;
        }

        std::optional<ToolRegistry::AdapterScope> scope;
        try {
            scope = registry_.openAdapter("mcp." + config.id.value + ".");
        } catch (const std::exception& error) {
            std::optional<Event> event;
            {
                const std::lock_guard lock(mutex_);
                event = setStateLocked(slots_[index], McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
            bus_.publish(std::move(*event));
            if (config.required) {
                throw McpError{McpErrorCode::ConfigInvalid, error.what()};
            }
            continue;
        }
        {
            const std::lock_guard lock(mutex_);
            slots_[index].scope = std::move(scope);
        }

        std::shared_ptr<McpClient> client;
        try {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now_());
            if (remaining.count() <= 0) {
                throw McpError{McpErrorCode::HandshakeTimeout, "startup deadline exceeded"};
            }
            const auto handshake = std::min(config_.handshake_timeout, remaining);
            client = makeClient(config, handshake);
            const McpServerId id = config.id;
            client->setNotificationHandler(
                [](std::string_view, const nlohmann::json&) {},
                [this, id] {
                    try {
                        refresh(id, {}).get();
                    } catch (const std::exception&) {
                    }
                });
        } catch (const McpError& error) {
            std::optional<Event> event;
            {
                const std::lock_guard lock(mutex_);
                event = setStateLocked(slots_[index], McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
            bus_.publish(std::move(*event));
            if (config.required) {
                throw;
            }
            continue;
        } catch (const std::exception& error) {
            std::optional<Event> event;
            {
                const std::lock_guard lock(mutex_);
                event = setStateLocked(slots_[index], McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
            bus_.publish(std::move(*event));
            if (config.required) {
                throw McpError{McpErrorCode::Internal, error.what()};
            }
            continue;
        }
        {
            const std::lock_guard lock(mutex_);
            slots_[index].client = client;
        }

        {
            std::optional<Event> event;
            {
                const std::lock_guard lock(mutex_);
                event = setStateLocked(slots_[index], McpServerState::Starting, {});
            }
            bus_.publish(std::move(*event));
        }

        try {
            client->start(cancel).get();
            std::vector<McpToolInfo> tools = client->listTools(cancel).get();
            std::vector<McpResourceInfo> resources;
            try {
                resources = client->listResources(cancel).get();
            } catch (const std::exception&) {
                resources.clear();
            }
            std::optional<Event> event;
            bool ready = false;
            {
                const std::lock_guard lock(mutex_);
                event = installToolsLocked(slots_[index], std::move(tools),
                                           std::move(resources));
                ready = slots_[index].state == McpServerState::Ready;
            }
            bus_.publish(std::move(*event));
            if (config.required && !ready) {
                throw McpError{McpErrorCode::HandshakeRejected,
                               "required server has no usable tools"};
            }
        } catch (const McpError& error) {
            std::optional<Event> event;
            {
                const std::lock_guard lock(mutex_);
                event = setStateLocked(slots_[index], McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
            bus_.publish(std::move(*event));
            if (config.required) {
                throw;
            }
        } catch (const std::exception& error) {
            std::optional<Event> event;
            {
                const std::lock_guard lock(mutex_);
                event = setStateLocked(slots_[index], McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
            bus_.publish(std::move(*event));
            if (config.required) {
                throw McpError{McpErrorCode::Internal, error.what()};
            }
        }
    }
    return Task<void>{};
}

Task<void> McpManager::refresh(McpServerId id, CancellationToken cancel) {
    McpServerConfig config;
    std::shared_ptr<McpClient> client;
    {
        const std::lock_guard lock(mutex_);
        if (shutdown_) {
            return Task<void>{};
        }
        ServerSlot* slot = findSlotLocked(id);
        if (slot == nullptr || slot->client == nullptr || slot->refreshing) {
            return Task<void>{};
        }
        slot->refreshing = true;
        config           = slot->config;
        client           = slot->client;
    }
    try {
        const McpServerState current = client->state();
        if (current != McpServerState::Ready && current != McpServerState::Degraded &&
            current != McpServerState::Stopped) {
            client->shutdown(std::chrono::milliseconds{0}).get();
            client->start(cancel).get();
        }
        std::vector<McpToolInfo> tools = client->listTools(cancel).get();
        std::vector<McpResourceInfo> resources;
        try {
            resources = client->listResources(cancel).get();
        } catch (const std::exception&) {
            resources.clear();
        }
        std::optional<Event> event;
        {
            const std::lock_guard lock(mutex_);
            ServerSlot* slot = findSlotLocked(id);
            if (slot != nullptr && !shutdown_) {
                event = installToolsLocked(*slot, std::move(tools),
                                           std::move(resources));
            }
        }
        if (event.has_value()) {
            bus_.publish(std::move(*event));
        }
    } catch (const McpError& error) {
        std::optional<Event> event;
        {
            const std::lock_guard lock(mutex_);
            ServerSlot* slot = findSlotLocked(id);
            if (slot != nullptr && !shutdown_) {
                event = setStateLocked(*slot, McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
        }
        if (event.has_value()) {
            bus_.publish(std::move(*event));
        }
        finishRefresh(id);
        if (config.required && !shutdown_) {
            throw;
        }
        return Task<void>{};
    } catch (const std::exception& error) {
        std::optional<Event> event;
        {
            const std::lock_guard lock(mutex_);
            ServerSlot* slot = findSlotLocked(id);
            if (slot != nullptr && !shutdown_) {
                event = setStateLocked(*slot, McpServerState::Failed,
                                       mcp_failure_reason(error));
            }
        }
        if (event.has_value()) {
            bus_.publish(std::move(*event));
        }
    }
    finishRefresh(id);
    return Task<void>{};
}

void McpManager::finishRefresh(const McpServerId& id) {
    {
        const std::lock_guard lock(mutex_);
        ServerSlot* slot = findSlotLocked(id);
        if (slot != nullptr) {
            slot->refreshing = false;
        }
    }
    retry_cv_.notify_all();
}

void McpManager::retryLoop() {
    set_current_thread_name("ymh-mcp-retry");
    std::unique_lock lock(mutex_);
    while (!retry_stop_) {
        const auto now = now_();
        std::optional<McpServerId> due;
        auto                       wake_at = now + std::chrono::seconds{1};
        for (ServerSlot& slot : slots_) {
            if (slot.client == nullptr || slot.refreshing) {
                continue;
            }
            const McpServerState client_state = slot.client->state();
            const bool           failed =
                client_state == McpServerState::Disconnected ||
                client_state == McpServerState::Failed ||
                slot.state == McpServerState::Failed;
            if (!failed) {
                continue;
            }
            if (slot.retry_at <= now) {
                due = slot.config.id;
                break;
            }
            if (slot.retry_at < wake_at) {
                wake_at = slot.retry_at;
            }
        }
        if (!due.has_value()) {
            retry_cv_.wait_until(lock, wake_at,
                                 [this] { return retry_stop_; });
            continue;
        }
        lock.unlock();
        try {
            refresh(*due, retry_cancel_.token()).get();
        } catch (const std::exception&) {
        }
        lock.lock();
    }
}

Task<void> McpManager::shutdown(std::chrono::milliseconds grace) {
    {
        const std::lock_guard lock(mutex_);
        if (shutdown_) {
            return Task<void>{};
        }
        shutdown_ = true;
        retry_stop_ = true;
    }
    retry_cancel_.cancel();
    retry_cv_.notify_all();
    if (retry_thread_.joinable()) {
        retry_thread_.join();
    }
    const std::size_t slot_count = slots_.size();
    for (std::size_t index = 0; index < slot_count; ++index) {
        std::shared_ptr<McpClient> client;
        {
            const std::lock_guard lock(mutex_);
            client = slots_[index].client;
        }
        if (client != nullptr) {
            try {
                client->shutdown(grace).get();
            } catch (const std::exception&) {
            }
        }
        std::optional<Event> event;
        {
            const std::lock_guard lock(mutex_);
            ServerSlot& slot = slots_[index];
            slot.scope.reset();
            slot.tool_count = 0;
            event = setStateLocked(slot, McpServerState::Stopped, {});
        }
        bus_.publish(std::move(*event));
    }
    return Task<void>{};
}

std::vector<McpServerStatus> McpManager::statuses() const {
    const std::lock_guard lock(mutex_);
    std::vector<McpServerStatus> result;
    result.reserve(slots_.size());
    for (const ServerSlot& slot : slots_) {
        McpServerStatus status =
            slot.client != nullptr ? slot.client->status() : McpServerStatus{};
        status.id = slot.config.id;
        status.state = slot.state;
        status.tool_count = slot.tool_count;
        status.skipped_tools = slot.skipped_tools;
        if (!slot.last_error.empty()) {
            status.last_error = slot.last_error;
        }
        result.push_back(std::move(status));
    }
    std::sort(result.begin(), result.end(),
              [](const McpServerStatus& left, const McpServerStatus& right) {
                  return left.id < right.id;
              });
    return result;
}

void McpManager::setClientFactory(McpClientFactory factory) {
    if (factory) {
        factory_ = std::move(factory);
    }
}

} // namespace ymh
