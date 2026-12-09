#include "ymh/host/host_runtime.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "ymh/agent/agent.hpp"
#include "ymh/agent/agent_registry.hpp"
#include "ymh/agent/context_snapshot.hpp"
#include "ymh/agent/model_selection.hpp"
#include "ymh/agent/plan_mode_controller.hpp"
#include "ymh/agent/preset.hpp"
#include "ymh/agent/prompt_images.hpp"
#include "ymh/agent/turn_executor.hpp"
#include "ymh/agent/workspace_runtime.hpp"
#include "ymh/commands/command.hpp"
#include "ymh/commands/command_registry.hpp"
#include "ymh/core/clock.hpp"
#include "ymh/core/logging.hpp"
#include "ymh/host/workspace_host.hpp"
#include "ymh/session/checkpoints.hpp"
#include "ymh/session/errors.hpp"
#include "ymh/session/events.hpp"
#include "ymh/session/session.hpp"
#include "ymh/session/session_manager.hpp"
#include "ymh/session/text.hpp"
#include "ymh/skills/skill_catalog.hpp"
#include "ymh/transport/protocol_server.hpp"

namespace ymh {
namespace {

// The daemon's bounded replay batch (errata §4.3.2; protocol_server.cpp's
// kReplayBatch is file-local, so the bound is restated here).
constexpr std::size_t kMaxReplayBatch = 256;

constexpr std::string_view kBase64UrlAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

constexpr std::string_view kCursorPrefix = "s1:";

std::string base64url_encode(std::string_view input) {
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    std::size_t index = 0;
    while (index + 3 <= input.size()) {
        const std::uint32_t block = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input[index])) << 16) |
                                    (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input[index + 1])) << 8) |
                                    static_cast<std::uint32_t>(static_cast<std::uint8_t>(input[index + 2]));
        out.push_back(kBase64UrlAlphabet[(block >> 18) & 0x3F]);
        out.push_back(kBase64UrlAlphabet[(block >> 12) & 0x3F]);
        out.push_back(kBase64UrlAlphabet[(block >> 6) & 0x3F]);
        out.push_back(kBase64UrlAlphabet[block & 0x3F]);
        index += 3;
    }
    const std::size_t remaining = input.size() - index;
    if (remaining == 1) {
        const std::uint32_t block =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(input[index])) << 16;
        out.push_back(kBase64UrlAlphabet[(block >> 18) & 0x3F]);
        out.push_back(kBase64UrlAlphabet[(block >> 12) & 0x3F]);
    } else if (remaining == 2) {
        const std::uint32_t block =
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input[index])) << 16) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(input[index + 1])) << 8);
        out.push_back(kBase64UrlAlphabet[(block >> 18) & 0x3F]);
        out.push_back(kBase64UrlAlphabet[(block >> 12) & 0x3F]);
        out.push_back(kBase64UrlAlphabet[(block >> 6) & 0x3F]);
    }
    return out;
}

std::optional<std::string> base64url_decode(std::string_view input) {
    static const std::array<std::int16_t, 256> table = [] {
        std::array<std::int16_t, 256> decoded{};
        decoded.fill(-1);
        for (std::size_t index = 0; index < kBase64UrlAlphabet.size(); ++index) {
            decoded[static_cast<std::uint8_t>(kBase64UrlAlphabet[index])] =
                static_cast<std::int16_t>(index);
        }
        return decoded;
    }();

    std::string out;
    out.reserve((input.size() * 3) / 4);
    std::uint32_t buffer = 0;
    int bits = 0;
    for (const char character : input) {
        const std::int16_t value = table[static_cast<std::uint8_t>(character)];
        if (value < 0) {
            return std::nullopt;
        }
        buffer = (buffer << 6) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
        }
    }
    if (bits >= 6) {
        return std::nullopt;
    }
    if (bits > 0 && (buffer & ((1u << bits) - 1u)) != 0) {
        return std::nullopt;
    }
    return out;
}

Message message_from_json(const nlohmann::json& value) {
    if (value.is_string()) {
        Message message;
        message.role = Role::User;
        ContentBlock block;
        block.kind = ContentBlockKind::Text;
        block.text = value.get<std::string>();
        message.content.push_back(std::move(block));
        return message;
    }
    return value.get<Message>();
}

Message user_message_from_json(const nlohmann::json& value,
                               const std::filesystem::path& workspace_root) {
    Message message = message_from_json(value);
    const PromptImageResult attached = attach_prompt_images(message, workspace_root);
    for (const std::string& warning : attached.warnings) {
        category_logger(LogCategory::Agent).warn(warning);
    }
    return message;
}

// 19 §4.3: the text of the first Text content block, or empty when there is
// none. Used only to derive an advisory auto-title; later text blocks are
// deliberately not concatenated (R2-03).
std::string first_text_of(const Message& message) {
    for (const ContentBlock& block : message.content) {
        if (block.kind == ContentBlockKind::Text) {
            return block.text;
        }
    }
    return {};
}

ContextMessage context_from_json(const nlohmann::json& value) {
    ContextMessage context;
    context.role = Role::User;
    if (value.is_string()) {
        context.text = value.get<std::string>();
        return context;
    }
    if (value.is_object()) {
        if (const auto role = value.find("role"); role != value.end() && role->is_string()) {
            if (const std::optional<Role> parsed = parse_role(role->get<std::string>());
                parsed.has_value()) {
                context.role = *parsed;
            }
        }
        context.text = value.value("text", std::string{});
        context.startsTurn = value.value("starts_turn", false);
    }
    return context;
}

bool is_watch_monitor(const std::vector<SessionId>& monitors, const SessionId& id) {
    return std::any_of(monitors.begin(), monitors.end(),
                       [&id](const SessionId& monitor) { return monitor == id; });
}

protocol::SessionSummary summary_for(const SessionHeader& header, const SessionOrderEntry& entry,
                                     bool internal = false) {
    protocol::SessionSummary summary;
    summary.id = header.id;
    summary.ordinal = entry.ordinal;
    summary.archived = entry.archived;
    summary.title = header.title;
    summary.kind = std::string(session_kind_name(header.kind));
    summary.updated_at_ms = header.updatedAt;
    summary.internal = internal || session_is_internal(header);
    return summary;
}

protocol::WorkspaceSummary workspace_summary(const WorkspaceRecord& record) {
    protocol::WorkspaceSummary summary;
    summary.id = protocol::WorkspaceId{record.id.value};
    summary.canonical_path = record.canonicalPath.string();
    summary.display_title = record.displayTitle;
    if (record.host.has_value()) {
        summary.host_pid = record.host->pid;
        summary.boot_id = protocol::HostBootId{record.host->bootId.value};
    }
    return summary;
}

std::string mcp_status_detail(const Event& event) {
    const nlohmann::json& payload = event.payload;
    std::string detail = "mcp ";
    detail += payload.value("server", std::string{"?"});
    detail += " ";
    detail += payload.value("state", std::string{"unknown"});
    detail += " tools=";
    detail += std::to_string(payload.value("tool_count", static_cast<std::size_t>(0)));
    const std::string reason = payload.value("reason", std::string{});
    if (!reason.empty()) {
        const std::size_t newline = reason.find('\n');
        detail += " ";
        detail += newline == std::string::npos ? reason : reason.substr(0, newline);
    }
    return mcp_truncate_utf8(detail, 256);
}

nlohmann::json skill_list_json(const SkillCatalog& catalog) {
    nlohmann::json skills = nlohmann::json::array();
    for (const Skill& skill : catalog.all()) {
        skills.push_back(nlohmann::json{{"name", skill.meta.name.value},
                                        {"display_name", skill.meta.display_name},
                                        {"description", skill.meta.description},
                                        {"trust", std::string{skill_trust_name(skill.trust)}},
                                        {"source", std::string{skill_source_name(skill.source)}},
                                        {"version", skill.meta.version},
                                        {"tags", skill.meta.tags},
                                        {"allowed_tools", skill.meta.allowed_tools},
                                        {"argument_hint", skill.meta.argument_hint}});
    }
    nlohmann::json warnings = nlohmann::json::array();
    for (const SkillLoadWarning& warning : catalog.warnings()) {
        warnings.push_back(nlohmann::json{{"file", warning.file.string()},
                                          {"reason", warning.reason}});
    }
    const bool truncated =
        catalog.index_section().find("more skills not shown") != std::string::npos;
    const std::string note = catalog.config().expose_workspace
                                 ? "workspace skills are exposed to the model"
                                 : std::string{};
    return nlohmann::json{{"skills", std::move(skills)},
                          {"truncated", truncated},
                          {"warnings", std::move(warnings)},
                          {"note", note}};
}

nlohmann::json skill_show_json(const Skill& skill) {
    return nlohmann::json{{"name", skill.meta.name.value},
                          {"display_name", skill.meta.display_name},
                          {"description", skill.meta.description},
                          {"trust", std::string{skill_trust_name(skill.trust)}},
                          {"source", std::string{skill_source_name(skill.source)}},
                          {"version", skill.meta.version},
                          {"tags", skill.meta.tags},
                          {"allowed_tools", skill.meta.allowed_tools},
                          {"argument_hint", skill.meta.argument_hint},
                          {"body", skill.body}};
}

// 45-D6.9 / 70-D9: the mcp.status serializer. It emits the shared base schema
// ({id,state,tool_count,skipped:<int>,has_error}) plus the mcp.status-only
// `connected` and `skipped_tools`, and — for a non-connected server with a cause —
// the bounded, redacted `reason` (the raw `last_error` is never shipped).
nlohmann::json mcp_status_json(const std::vector<McpServerStatus>& statuses) {
    nlohmann::json servers = nlohmann::json::array();
    std::size_t    tool_total = 0;
    for (const McpServerStatus& status : statuses) {
        const bool connected = status.state == McpServerState::Ready;
        tool_total += status.tool_count;
        nlohmann::json server{{"id", status.id.value},
                              {"state", std::string{mcp_state_token(status.state)}},
                              {"connected", connected},
                              {"tool_count", status.tool_count},
                              {"skipped", status.skipped_tools.size()},
                              {"skipped_tools", status.skipped_tools},
                              {"has_error", !status.last_error.empty()}};
        if (!connected && !status.last_error.empty()) {
            server["reason"] = status.last_error;
        }
        servers.push_back(std::move(server));
    }
    return nlohmann::json{{"servers", std::move(servers)}, {"tool_total", tool_total}};
}

// 45-D9.3: the daemon-active preset is the LAST `agent_preset/selected` event,
// falling back to the creation-time header preset only when the log has none.
std::string fold_active_preset(const Session& session) {
    std::string active;
    for (const EventRecord& record : session.events()) {
        if (record.event.type == EventType::AgentPresetSelected) {
            active = record.event.payload.value("agent_preset", std::string{});
        }
    }
    if (active.empty()) {
        active = session.header().agent_preset.value_or("");
    }
    return active;
}

// 45-D9.3: the agent.list result. `blank` is the daemon's 42-I3 predicate; with
// no session there is nothing to test, so `blank`/`can_select` are false.
nlohmann::json agent_list_json(AgentPresetRoster& roster, const Session* session) {
    const std::vector<AgentPreset> presets = roster.list();
    const std::string              active =
        session != nullptr ? fold_active_preset(*session) : std::string{};
    const bool blank = session != nullptr && AgentPresetRoster::is_blank(*session);
    nlohmann::json agents = nlohmann::json::array();
    for (const AgentPreset& preset : presets) {
        agents.push_back(nlohmann::json{
            {"id", preset.id},
            {"display_name", preset.display_name},
            {"blank", blank},
            {"can_select", blank && preset.id != active},
        });
    }
    return nlohmann::json{{"agents", std::move(agents)},
                          {"active", active},
                          {"default", roster.config().default_id.value_or("")}};
}

} // namespace

HostRuntime::HostRuntime(WorkspaceRuntime& runtime,
                         WorkspaceRegistry& registry,
                         HostIdentity identity,
                         protocol::ProtocolServer& server,
                         TurnExecutor& turns,
                         PermissionBroker& broker,
                         EventForwarder forwarder,
                         LiveEventForwarder live_forwarder,
                         HandoffNoticeForwarder handoff_notice)
    : runtime_(runtime),
      registry_(registry),
      identity_(std::move(identity)),
      server_(&server),
      turns_(turns),
      broker_(broker),
      forwarder_(std::move(forwarder)),
      live_forwarder_(std::move(live_forwarder)),
      handoff_notice_(std::move(handoff_notice)) {
    wireServer();
    startForwarding();
}

HostRuntime::HostRuntime(WorkspaceRuntime& runtime,
                         WorkspaceRegistry& registry,
                         HostIdentity identity,
                         TurnExecutor& turns,
                         PermissionBroker& broker,
                         EventForwarder forwarder,
                         LiveEventForwarder live_forwarder,
                         HandoffNoticeForwarder handoff_notice)
    : runtime_(runtime),
      registry_(registry),
      identity_(std::move(identity)),
      turns_(turns),
      broker_(broker),
      forwarder_(std::move(forwarder)),
      live_forwarder_(std::move(live_forwarder)),
      handoff_notice_(std::move(handoff_notice)) {
    startForwarding();
}

HostRuntime::~HostRuntime() {
    broker_.set_subscriber_count({});
    committed_subscription_.unsubscribe();
    live_subscription_.unsubscribe();
}

void HostRuntime::attachServer(protocol::ProtocolServer& server) {
    server_ = &server;
    wireServer();
}

void HostRuntime::wireServer() {
    if (server_ == nullptr) {
        return;
    }
    broker_.set_subscriber_count(
        [this](SessionId session) { return subscriberCount(session); });
    server_->set_subscribe_observer([this](const SessionId& session, protocol::ClientId client) {
        onSubscriberAttached(session, client);
    });
}

void HostRuntime::startForwarding() {
    if (forwarding_) {
        return;
    }
    forwarding_ = true;
    // 24-D6/24-D12: the live channel carries the live-only events. MCP status
    // is handled inline; a live-only `AssistantChunk` (29-D4) is forwarded to
    // subscribed clients so the live delta feed survives the daemon boundary
    // (26 §5.2 Wave 2 / 29 §4.2). The committed channel carries the
    // `EventRecord` (with its store `Sequence`) so the forwarder never re-reads
    // the store (AL16/AL17).
    live_subscription_ = runtime_.bus().subscribe([this](const Event& event) {
        if (event.type == EventType::McpServerStatusChanged) {
            if (server_ != nullptr) {
                server_->onMcpServerStatus(mcp_status_detail(event));
            }
            return;
        }
        if (event.type == EventType::Notification) {
            // A notification is attention, not session state. Broadcast a
            // host-wide notice so a supervisor viewing another session or
            // workspace rings, and keep the session live event for Automation
            // clients such as `ymh run`.
            std::string message;
            if (event.payload.is_object()) {
                message = event.payload.value("message", std::string{});
            }
            if (notification_forwarder_) {
                notification_forwarder_(event.session_id, std::move(message));
            } else if (server_ != nullptr) {
                server_->onNotification(event.session_id, std::move(message));
            }
            if (live_forwarder_) {
                live_forwarder_(event);
            } else if (server_ != nullptr) {
                server_->onLiveEvent(event);
            }
            return;
        }
        if (event.type != EventType::AssistantChunk) {
            return;
        }
        if (live_forwarder_) {
            live_forwarder_(event);
        } else if (server_ != nullptr) {
            server_->onLiveEvent(event);
        }
    });
    committed_subscription_ = runtime_.bus().subscribeCommitted(
        [this](const EventRecord& record) { handleCommittedRecord(record); });
}

void HostRuntime::setShutdownHook(std::function<void(ymh::ShutdownReason)> hook) {
    shutdown_hook_ = std::move(hook);
}

void HostRuntime::setNotificationForwarder(NotificationForwarder forwarder) {
    notification_forwarder_ = std::move(forwarder);
}

void HostRuntime::setOwnerSnapshotSource(OwnerSnapshotSource source) {
    owner_snapshot_source_ = std::move(source);
}

void HostRuntime::setState(protocol::HostState state) noexcept {
    state_.store(state);
}

void HostRuntime::publishSubscriberCount(const SessionId& session, std::size_t count) {
    std::lock_guard<std::mutex> lock(subscriber_mutex_);
    subscriber_counts_[session.value] = count;
}

void HostRuntime::refreshSubscriberCount(const SessionId& session) {
    if (server_ == nullptr) {
        return;
    }
    publishSubscriberCount(session, server_->sessionSubscriberCount(session));
}

void HostRuntime::onSubscriberAttached(const SessionId& session, protocol::ClientId) {
    refreshSubscriberCount(session);
    if (server_ == nullptr) {
        return;
    }
    for (const protocol::PermissionRequest& request : broker_.pending(session)) {
        server_->onPermissionRequest(request);
    }
}

std::size_t HostRuntime::subscriberCount(const SessionId& session) const {
    std::lock_guard<std::mutex> lock(subscriber_mutex_);
    const auto found = subscriber_counts_.find(session.value);
    return found == subscriber_counts_.end() ? 0 : found->second;
}

void HostRuntime::handleCommittedRecord(const EventRecord& record) {
    const SessionId session = record.event.session_id;
    {
        std::lock_guard<std::mutex> lock(forward_mutex_);
        const auto it = last_forwarded_.find(session.value);
        const Sequence last = (it == last_forwarded_.end()) ? 0 : it->second;
        if (record.seq <= last) {
            return;                          // duplicate / out-of-order guard
        }
        last_forwarded_[session.value] = record.seq;
    }
    if (forwarder_) {
        forwarder_(record);
    } else if (server_ != nullptr) {
        server_->onEventCommitted(record);
    }
}

void HostRuntime::ensureAgent(const SessionId& id) {
    // H1: the owning handle is held across the check; a temporary shared_ptr is
    // enough here because no raw pointer is dereferenced.
    if (runtime_.agents().findShared(id) != nullptr) {
        return;
    }
    std::expected<AgentId, AgentError> resumed = runtime_.agents().resume(id);
    if (!resumed.has_value()) {
        throw_mapped(map_agent_error(resumed.error()));
    }
    runtime_.replayUnreportedSettlements(id);
}

void HostRuntime::acquireLeaseOrThrow(const SessionId& id) {
    if (!runtime_.acquireLease(id)) {
        throw_mapped(WireError{protocol::code_value(protocol::AppCode::LeaseLost), "LeaseLost"});
    }
}

void HostRuntime::releaseLeaseIfDurable(const SessionId& id) {
    runtime_.releaseLease(id);
}

protocol::HostState HostRuntime::hostState() const {
    return state_.load();
}

protocol::HostStatusInfo HostRuntime::hostStatus() const {
    protocol::HostStatusInfo info;
    info.state = state_.load();
    info.workspace = protocol::WorkspaceId{identity_.workspace.value};
    info.boot_id = protocol::HostBootId{identity_.boot_id.value};
    info.pid = identity_.pid;
    info.active_session = active_session_;
    return info;
}

void HostRuntime::requestShutdown(protocol::ShutdownReason reason) {
    state_.store(protocol::HostState::Draining);
    if (shutdown_hook_) {
        shutdown_hook_(from_protocol(reason));
    }
}

std::shared_ptr<const std::vector<protocol::ClientInstanceId>>
HostRuntime::freshOwnerSnapshot() const {
    auto converted = std::make_shared<std::vector<protocol::ClientInstanceId>>();
    if (owner_snapshot_source_) {
        const std::shared_ptr<const std::vector<SupervisorId>> source = owner_snapshot_source_();
        if (source != nullptr) {
            converted->reserve(source->size());
            for (const SupervisorId& id : *source) {
                converted->push_back(protocol::ClientInstanceId{id.value});
            }
        }
    }
    return converted;
}

std::vector<protocol::WorkspaceSummary> HostRuntime::listWorkspaces() {
    return translate([&]() -> std::vector<protocol::WorkspaceSummary> {
        std::vector<protocol::WorkspaceSummary> summaries;
        for (const WorkspaceRecord& record : registry_.listWorkspaces()) {
            summaries.push_back(workspace_summary(record));
        }
        return summaries;
    });
}

protocol::WorkspaceDetail HostRuntime::showWorkspace(const protocol::WorkspaceId& id) {
    return translate([&]() -> protocol::WorkspaceDetail {
        const std::optional<WorkspaceRecord> record = registry_.findById(WorkspaceId{id.value});
        if (!record.has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownWorkspace),
                                   "UnknownWorkspace"});
        }
        protocol::WorkspaceDetail detail;
        detail.summary = workspace_summary(*record);
        detail.created_at_ms = record->createdAt;
        detail.updated_at_ms = record->updatedAt;
        return detail;
    });
}

std::vector<protocol::SessionSummary> HostRuntime::listSessions() {
    return translate([&]() -> std::vector<protocol::SessionSummary> {
        std::vector<SessionRef> refs;
        for (const SessionHeader& header : runtime_.store().list()) {
            refs.push_back(SessionRef{header.id, header.createdAt});
        }
        const std::vector<SessionOrderEntry> ordered =
            registry_.listSessionsOrdered(identity_.workspace, refs);
        const std::vector<SessionId> watch_monitors = runtime_.watch_monitor_sessions();
        std::vector<protocol::SessionSummary> summaries;
        summaries.reserve(ordered.size());
        for (const SessionOrderEntry& entry : ordered) {
            const std::optional<SessionHeader> header = runtime_.store().load(entry.sessionId);
            if (!header.has_value()) {
                continue;
            }
            protocol::SessionSummary summary =
                summary_for(*header, entry, is_watch_monitor(watch_monitors, header->id));
            // A session is OPEN iff the daemon holds a resident agent for it.
            // `session.list` still enumerates the whole store; the flag lets the
            // supervisor's Live switcher ignore stored-but-closed history.
            summary.live = runtime_.agents().findShared(header->id) != nullptr;
            summaries.push_back(std::move(summary));
        }
        return summaries;
    });
}

protocol::SessionDetail HostRuntime::showSession(const SessionId& id) {
    return translate([&]() -> protocol::SessionDetail {
        const std::optional<SessionHeader> header = runtime_.store().load(id);
        if (!header.has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        SessionOrderEntry entry;
        entry.sessionId = id;
        if (const std::optional<WorkspaceSessionRecord> record =
                registry_.findSession(identity_.workspace, id);
            record.has_value()) {
            entry.ordinal = record->ordinal;
            entry.archived = record->archived;
        }
        protocol::SessionDetail detail;
        detail.summary = summary_for(
            *header, entry,
            is_watch_monitor(runtime_.watch_monitor_sessions(), header->id));
        detail.header = nlohmann::json(*header);
        detail.event_count = runtime_.store().read(id, 0).size();
        return detail;
    });
}

nlohmann::json HostRuntime::showContext(const SessionId& id) {
    return translate([&]() -> nlohmann::json {
        const std::optional<SessionHeader> header = runtime_.store().load(id);
        if (!header.has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        const EventRange events = runtime_.store().read(id, 0);

        // Bind to named locals: ContextSnapshotInputs holds references, and a
        // temporary would dangle before build_context_snapshot() runs.
        std::optional<std::string> scope;
        if (std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id); agent != nullptr) {
            scope = runtime_.presets().scope_for(agent->id());
        }
        const std::vector<ToolSchema> tools = runtime_.context().tools(scope);
        const CompactionPolicy*       policy = runtime_.compaction_policy();

        // MCP status is best-effort (CTX-F6): a failure degrades to an empty
        // server section plus a note, never to a failed snapshot (M7).
        std::vector<McpServerStatus> servers;
        bool mcp_available = true;
        try {
            servers = runtime_.mcp_statuses();
        } catch (const std::exception&) {
            mcp_available = false;
        }

        // 25-D7 Rev 8: the window comes only from a truthful source — the
        // compaction policy's configured window. With no configured window the
        // bar stays inert (percentage "—"); the provider advertises no
        // model-aware window today, so there is no daemon-side fallback.
        const ContextBudget budget{
            policy != nullptr ? policy->context_window_tokens : 0,
            policy != nullptr ? policy->reserve_output_tokens : 0,
            policy != nullptr ? policy->effective_threshold_tokens() : 0,
        };
        const ContextSnapshotInputs inputs{*header,
                                           events,
                                           runtime_.agent_config().system_prompt,
                                           tools,
                                           servers,
                                           runtime_.estimator(),
                                           budget,
                                           256,
                                           mcp_available};
        const ContextSnapshot snapshot = build_context_snapshot(inputs);
        nlohmann::json out;
        to_json(out, snapshot);
        return out;
    });
}

protocol::SessionCreated HostRuntime::createSession(const nlohmann::json& params) {
    return translate([&]() -> protocol::SessionCreated {
        if (!params.is_null() && !params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const nlohmann::json object = params.is_object() ? params : nlohmann::json::object();

        SessionOptions options;
        options.serverProfile = object.value("server_profile", std::string{"interactive"});
        options.model         = runtime_.agent_config().model;
        options.model_name    = runtime_.agent_config().model_name;
        // 53-D2/H5: the `model` param is an `llm.models` NAME (or a literal id);
        // resolve it to the entry's wire id BEFORE it reaches the header/event.
        if (const auto model_it = object.find("model"); model_it != object.end()) {
            if (!model_it->is_string()) {
                throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                       "InvalidParams"});
            }
            const std::string                      requested = model_it->get<std::string>();
            const std::optional<ModelCatalogEntry> entry = runtime_.model_catalog().find(requested);
            if (!entry.has_value()) {
                throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                       "InvalidParams"});
            }
            options.model      = entry->model_id;
            options.model_name = entry->name;
        }
        options.title = object.value("title", std::string{});
        options.cwd = runtime_.root();
        if (object.contains("agent_preset")) {
            if (!object.at("agent_preset").is_string()) {
                throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                       "InvalidParams"});
            }
            const std::string preset = object.at("agent_preset").get<std::string>();
            if (!preset.empty()) {
                options.agent_preset = preset;
            }
        }
        options.permission_preset = runtime_.effective_permission_preset(options.agent_preset);
        if (object.contains("cwd")) {
            if (!object.at("cwd").is_string()) {
                throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                       "InvalidParams"});
            }
            std::error_code requested_error;
            const std::filesystem::path requested =
                std::filesystem::canonical(object.at("cwd").get<std::string>(), requested_error);
            std::error_code root_error;
            const std::filesystem::path root =
                std::filesystem::canonical(runtime_.root(), root_error);
            if (requested_error ||
                (!root_error && requested != root)) {
                throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                       "InvalidParams"});
            }
            options.cwd = requested;
        }

        std::expected<AgentId, AgentError> created = runtime_.agents().create(options);
        if (!created.has_value()) {
            throw_mapped(map_agent_error(created.error()));
        }
        // H8/S4: hold the owning agent handle while reading its session id.
        // A concurrent finalizeAll can erase the map entry between create() and
        // this lookup, so getShared may legitimately return null (24-D14/AL31).
        std::shared_ptr<AgentLoop> createdAgent = runtime_.agents().getShared(*created);
        if (createdAgent == nullptr) {
            throw_mapped(map_agent_error(
                AgentError{AgentErrorCode::AgentDisposed, "agent disposed during create"}));
        }
        const SessionId session = createdAgent->session();
        acquireLeaseOrThrow(session);
        try {
            registry_.addSession(identity_.workspace, session);
        } catch (const RegistryError& error) {
            throw_mapped(map_registry_error(error));
        }

        const std::optional<SessionHeader> header = runtime_.store().load(session);
        protocol::SessionCreated result;
        result.session = session;
        result.header = header.has_value() ? nlohmann::json(*header) : nlohmann::json::object();
        return result;
    });
}

protocol::SessionRenamedResult HostRuntime::renameSession(const nlohmann::json& params) {
    return translate([&]() -> protocol::SessionRenamedResult {
        if (!params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const auto session_it = params.find("session");
        const auto title_it   = params.find("title");
        if (session_it == params.end() || !session_it->is_string() ||
            title_it == params.end() || !title_it->is_string()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const SessionId id{session_it->get<std::string>()};
        std::string normalized;
        try {
            normalized = normalize_title(title_it->get<std::string>());
        } catch (const std::invalid_argument&) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        // S2: hold an owning session handle across the manager call so the
        // Session cannot be erased under it.
        std::shared_ptr<Session> renamed = runtime_.sessions().sessionPtr(id);
        (void)runtime_.sessions().renameSession(id, normalized);
        return protocol::SessionRenamedResult{id, std::move(normalized)};
    });
}

protocol::SetModeResult HostRuntime::setSessionMode(const nlohmann::json& params) {
    return translate([&]() -> protocol::SetModeResult {
        if (!params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const auto session_it = params.find("session");
        const auto active_it  = params.find("active");
        if (session_it == params.end() || !session_it->is_string() ||
            active_it == params.end() || !active_it->is_boolean()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const SessionId id{session_it->get<std::string>()};
        const bool      active = active_it->get<bool>();
        // agentStatus throws UnknownSession for an id the daemon does not know.
        const bool turn_open = agentStatus(id) != "Idle";
        std::shared_ptr<Session> session = runtime_.sessions().sessionPtr(id);
        const PlanModeSetResult result = runtime_.plan_mode().set(*session, turn_open, active);
        const bool effective =
            result == PlanModeSetResult::Committed || result == PlanModeSetResult::Queued
                ? active
                : runtime_.plan_mode().active(*session);
        return protocol::SetModeResult{id, effective, result == PlanModeSetResult::Queued};
    });
}

protocol::SandboxSetResult HostRuntime::setSandbox(const nlohmann::json& params) {
    return translate([&]() -> protocol::SandboxSetResult {
        if (!params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const auto session_it = params.find("session");
        if (session_it == params.end() || !session_it->is_string()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const SessionId id{session_it->get<std::string>()};
        // Throws UnknownSession for an id the daemon does not know.
        std::shared_ptr<Session> session = runtime_.sessions().sessionPtr(id);

        auto invalid = []() {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        };
        bool changed = false;
        if (const auto mode_it = params.find("mode"); mode_it != params.end()) {
            if (!mode_it->is_string()) {
                invalid();
            }
            const std::string raw = mode_it->get<std::string>();
            const std::string mode = raw == "read-only"       ? "read-only"
                                     : raw == "workspace-write" || raw == "workspace"
                                         ? "workspace-write"
                                     : raw == "danger-full-access" || raw == "unrestricted"
                                         ? "danger-full-access"
                                         : std::string{};
            if (mode.empty()) {
                invalid();
            }
            session->append(payload::SandboxModeChanged{mode, "sandbox.set"});
            changed = true;
        }
        if (const auto policy_it = params.find("policy"); policy_it != params.end()) {
            if (!policy_it->is_string()) {
                invalid();
            }
            const std::string policy = policy_it->get<std::string>();
            if (policy != "ask" && policy != "never") {
                invalid();
            }
            session->append(payload::ApprovalPolicyChanged{policy});
            changed = true;
        }
        if (const auto preset_it = params.find("preset"); preset_it != params.end()) {
            if (!preset_it->is_string() || preset_it->get<std::string>().empty()) {
                invalid();
            }
            session->append(payload::PermissionPresetSelected{preset_it->get<std::string>()});
            changed = true;
        }
        if (!changed) {
            invalid();
        }

        const SandboxPolicyService& service = runtime_.environment().sandboxPolicy();
        const SandboxPolicy deployment      = service.resolveDeployment();
        const SandboxMode   mode            = service.overrideOf(id).value_or(deployment.mode);
        const std::string   mode_name = mode == SandboxMode::ReadOnly     ? "read-only"
                                        : mode == SandboxMode::WorkspaceWrite ? "workspace-write"
                                                                              : "danger-full-access";
        const std::string policy =
            service.approvalPolicy(id) == ApprovalPolicy::Never ? "never" : "ask";
        // 119-D17: make the change model-visible on the next call.
        payload::ContextInjected note;
        note.id      = make_event_id().value;
        note.role    = Role::User;
        note.text    = "sandbox: mode=" + mode_name + " approval=" + policy +
                       "; applies to subsequent calls";
        note.source  = plugin_message_source("ymh.sandbox", ContextFormed(ContextForm::Notice));
        note.context = ContextFormed(ContextForm::Notice);
        session->append(note);
        return protocol::SandboxSetResult{id, mode_name, policy};
    });
}

protocol::SandboxStateResult HostRuntime::sandboxState(const nlohmann::json& params) {
    return translate([&]() -> protocol::SandboxStateResult {
        if (!params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const auto session_it = params.find("session");
        if (session_it == params.end() || !session_it->is_string()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const SessionId id{session_it->get<std::string>()};
        (void)runtime_.sessions().sessionPtr(id);  // throws UnknownSession
        const SandboxPolicyService& service = runtime_.environment().sandboxPolicy();
        const SandboxPolicy deployment      = service.resolveDeployment();
        const SandboxMode   mode            = service.overrideOf(id).value_or(deployment.mode);
        const std::string   mode_name = mode == SandboxMode::ReadOnly     ? "read-only"
                                        : mode == SandboxMode::WorkspaceWrite ? "workspace-write"
                                                                              : "danger-full-access";
        const std::string policy =
            service.approvalPolicy(id) == ApprovalPolicy::Never ? "never" : "ask";
        const SandboxProvider& provider = runtime_.environment().sandbox();
        std::string            enforcement = "bypassed";
        if (mode != SandboxMode::DangerFullAccess) {
            const auto level = provider.enforcement(mode);
            enforcement = !level.has_value() ? "unavailable"
                          : *level == SandboxEnforcement::Full ? "full"
                                                               : "partial";
        }
        return protocol::SandboxStateResult{id, mode_name, policy,
                                            std::string{provider.backend()}, enforcement};
    });
}

protocol::SetModelResult HostRuntime::setSessionModel(const nlohmann::json& params) {
    return translate([&]() -> protocol::SetModelResult {
        if (!params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const auto session_it = params.find("session");
        const auto model_it   = params.find("model");
        if (session_it == params.end() || !session_it->is_string() ||
            model_it == params.end() || !model_it->is_string() ||
            model_it->get_ref<const std::string&>().empty()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const SessionId                        id{session_it->get<std::string>()};
        const std::optional<ModelCatalogEntry> entry =
            runtime_.model_catalog().find(model_it->get<std::string>());
        if (!entry.has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        // 54-D4: reject only a target whose endpoint NAME is not in the daemon's
        // routable set. Membership is by name; `base_url` is not compared and a
        // shared ProviderId neither satisfies nor defeats the guard.
        if (!runtime_.is_routable_endpoint(entry->endpoint.name)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::EndpointNotRouted),
                                   "EndpointNotRouted"});
        }
        // agentStatus throws UnknownSession for an id the daemon does not know.
        const bool turn_open = agentStatus(id) != "Idle";
        std::shared_ptr<Session> session = runtime_.sessions().sessionPtr(id);
        const ModelSelection     selection{entry->model_id, entry->name, entry->endpoint.name,
                                           entry->parameters, entry->profile,
                                           entry->endpoint.provider};
        const ModelSetResult result =
            runtime_.model_selection().set(*session, turn_open, selection);
        return protocol::SetModelResult{id, entry->model_id, entry->name,
                                        result == ModelSetResult::Queued};
    });
}

protocol::SessionResumed HostRuntime::resumeSession(const SessionId& id) {
    return translate([&]() -> protocol::SessionResumed {
        std::expected<AgentId, AgentError> resumed = runtime_.agents().resume(id);
        if (!resumed.has_value()) {
            throw_mapped(map_agent_error(resumed.error()));
        }
        acquireLeaseOrThrow(id);
        runtime_.replayUnreportedSettlements(id);
        return protocol::SessionResumed{id, agentStatus(id)};
    });
}

protocol::SessionCreated HostRuntime::forkSession(const SessionId& id,
                                                  std::optional<std::int64_t> seed_length) {
    return translate([&]() -> protocol::SessionCreated {
        if (seed_length.has_value() && *seed_length < 0) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::InvalidForkBoundary),
                                   "InvalidForkBoundary"});
        }
        // S3: hold an owning parent handle across the manager call. Its resolved
        // view length is the default boundary when `seed_length` is absent.
        std::shared_ptr<Session> parent = runtime_.sessions().sessionPtr(id);
        const std::int64_t resolved =
            seed_length.has_value()
                ? *seed_length
                : static_cast<std::int64_t>(parent->events().size());
        const SessionId child =
            runtime_.sessions().forkSession(id, static_cast<std::size_t>(resolved));
        acquireLeaseOrThrow(child);
        std::expected<AgentId, AgentError> resumed = runtime_.agents().resume(child);
        if (!resumed.has_value()) {
            throw_mapped(map_agent_error(resumed.error()));
        }
        try {
            registry_.addSession(identity_.workspace, child);
        } catch (const RegistryError& error) {
            throw_mapped(map_registry_error(error));
        }
        const std::optional<SessionHeader> header = runtime_.store().load(child);
        protocol::SessionCreated result;
        result.session = child;
        result.header = header.has_value() ? nlohmann::json(*header) : nlohmann::json::object();
        return result;
    });
}

protocol::RewindTargets HostRuntime::rewindTargets(const SessionId& id) {
    return translate([&]() -> protocol::RewindTargets {
        if (!runtime_.store().load(id).has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        const EventRange view = runtime_.store().read(id, 0);
        protocol::RewindTargets result;
        result.view_length = static_cast<std::int64_t>(view.size());
        for (std::size_t i = 1; i < view.size(); ++i) {
            if (view[i].event.type != EventType::TurnStarted) {
                continue;
            }
            const auto started = view[i].event.payload.get<payload::TurnStarted>();
            if (started.origin != payload::TurnOrigin::User) {
                continue;
            }
            if (view[i - 1].event.type != EventType::UserMessage) {
                continue;
            }
            const auto prompt = view[i - 1].event.payload.get<payload::UserMessage>();
            protocol::RewindTarget target;
            target.session        = id;
            target.turn           = started.turn;
            target.boundary_index = static_cast<std::int64_t>(i - 1);
            target.started_at_ms  = epoch_ms(view[i].event.timestamp);
            target.prompt         = text_of_blocks(prompt.content);
            target.file_change_count =
                checkpoints_ == nullptr
                    ? 0
                    : checkpoints_->revertible_count(id, TurnId{started.turn});
            result.targets.push_back(std::move(target));
        }
        return result;
    });
}

protocol::RestoreReport HostRuntime::restoreCode(const SessionId& id, TurnId turn) {
    return translate([&]() -> protocol::RestoreReport {
        if (!runtime_.store().load(id).has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        const std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
        if (agent != nullptr) {
            switch (agent->state()) {
                case AgentState::Thinking:
                case AgentState::CallingTool:
                case AgentState::WaitingForPermission:
                case AgentState::WaitingForInput:
                case AgentState::Cancelling:
                    throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                           "turn in progress"});
                case AgentState::Idle:
                case AgentState::Error:
                    break;
            }
        }
        if (checkpoints_ == nullptr) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::StoreUnavailable),
                                   "StoreUnavailable"});
        }
        const CheckpointRestoreReport domain =
            checkpoints_->restore(runtime_.environment(), id, turn);
        protocol::RestoreReport out;
        out.restored = domain.restored;
        out.skipped  = domain.skipped;
        out.failed   = domain.failed;
        out.changed  = domain.changed;
        out.expired  = domain.expired;
        out.detail   = domain.detail;
        return out;
    });
}

void HostRuntime::closeSession(const SessionId&) {
    // 24-D10/AL23 (§7.2.2 H2): detach-only. `session.close` ends observation,
    // and `ProtocolServer` ends the calling client's subscription. The daemon
    // owns the turn, so close must NOT cancel/dispose the agent, close the PTY,
    // or erase the resident session. The shipped cancel-on-close was the bug.
}

bool HostRuntime::hasPendingWork(const SessionId& id) const {
    // 24-D4/AL6: the queue-aware OR. A prompt is pending in two places — the
    // agent inbox/turn (visible to `AgentRegistry::hasPendingWork`) and the
    // executor queue/active slot (invisible before this predicate). The OR
    // belongs here because `HostRuntime` owns both; putting it inside
    // `AgentRegistry` would be a layering inversion (§5.1).
    return runtime_.agents().hasPendingWork(id) || turns_.inFlight(id) > 0;
}

void HostRuntime::deleteSession(const SessionId& id, bool only_if_empty, bool force) {
    translate([&]() {
        const bool mid_turn = [&] {
            if (hasPendingWork(id)) {
                return true;
            }
            // H3: hold the owning handle across the state switch.
            std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
            if (agent == nullptr) {
                return false;
            }
            switch (agent->state()) {
                case AgentState::Thinking:
                case AgentState::CallingTool:
                case AgentState::WaitingForPermission:
                case AgentState::WaitingForInput:
                case AgentState::Cancelling:
                    return true;
                case AgentState::Idle:
                case AgentState::Error:
                    return false;
            }
            return false;
        }();
        if (mid_turn) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "turn in progress"});
        }

        if (!force && active_session_.has_value() && active_session_->value == id.value) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "active session"});
        }

        if (only_if_empty && !runtime_.store().isUnprompted(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "session is not empty"});
        }

        if (runtime_.store().hasDependents(id)) {
            throw DependentSessionError("session has dependent children: " + id.value);
        }

        runtime_.environment().pty().closeSession(id);
        // H4: hold the owning handle across the dispose call.
        if (std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id); agent != nullptr) {
            runtime_.agents().dispose(agent->id());
        }

        try {
            registry_.removeSession(identity_.workspace, id);
        } catch (const RegistryError& error) {
            throw_mapped(map_registry_error(error));
        }

        runtime_.sessions().deleteSession(id, only_if_empty);
        runtime_.plan_mode().erase(id);
        runtime_.model_selection().erase(id);
        if (checkpoints_ != nullptr) {
            checkpoints_->removeSession(id);
        }

        if (active_session_.has_value() && active_session_->value == id.value) {
            active_session_.reset();
        }
    });
}

void HostRuntime::activateSession(const SessionId& id) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        if (!turns_.submit(id, [this, id]() { runtime_.agents().activateSession(id); })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
        active_session_ = id;
    });
}

void HostRuntime::suspendSession(const SessionId& id) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        runtime_.agents().suspendSession(id);
        if (active_session_.has_value() && active_session_->value == id.value) {
            active_session_.reset();
        }
    });
}

void HostRuntime::compactSession(const SessionId& id) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        if (!turns_.submit(id, [this, id]() {
                (void)runtime_.agents().requestCompaction(id);
            })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
    });
}

void HostRuntime::invokeCommand(const SessionId& id, std::string_view line,
                                CommandSource source) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        if (!turns_.submit(id, [this, id, text = std::string(line), source]() {
                std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
                if (agent == nullptr) {
                    return;
                }
                const CommandOutcome outcome = runtime_.commands().invoke(*agent, text, source);
                if (handoff_notice_) {
                    handoff_notice_(id, outcome.text);
                } else if (server_ != nullptr) {
                    server_->onHandoffResult(id, outcome.text);
                }
            })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
    });
}

void HostRuntime::agentPrompt(const SessionId& id, const nlohmann::json& message) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        const Message parsed = user_message_from_json(message, runtime_.root());
        // 19 §4.3: advisory first-turn auto-name. maybeAutoName is a no-op
        // unless RN5/RN6 hold; the own-log scan, title read, and append run as
        // one critical section on the session's appendMutex_ (I18), so it
        // cannot race a TurnExecutor worker append. The append is synchronous,
        // so a second prompt cannot re-fire it. Auto-naming must not fail the
        // user's prompt: a LeaseLost/StoreError means only that the cosmetic
        // name was not written (the transaction rolled back), so swallow it and
        // log at Warn. Any other exception is a genuine bug and propagates.
        // S1: hold an owning session handle across the manager call.
        std::shared_ptr<Session> named = runtime_.sessions().sessionPtr(id);
        try {
            static_cast<void>(runtime_.sessions().maybeAutoName(id, first_text_of(parsed)));
        } catch (const StoreError& error) {
            category_logger(LogCategory::Session)
                .warn(std::string{"auto-name skipped: "} + error.what());
        }
        if (!turns_.submit(id, [this, id, parsed]() {
                // A new turn is the permission-config boundary: a running
                // daemon re-reads the layered config here so an edit takes
                // effect without a restart. The runtime no-ops when unchanged.
                (void)runtime_.reload_permissions();
                // W3: resolve the owning handle at body start and hold it.
                std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
                if (agent != nullptr) {
                    agent->send(parsed);
                }
            })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
    });
}

void HostRuntime::agentFollowup(const SessionId& id, const nlohmann::json& message) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        const Message parsed = user_message_from_json(message, runtime_.root());
        if (!turns_.submit(id, [this, id, parsed]() {
                // A follow-up can start an idle turn; refresh permissions first
                // so the queued message sees the current rules.
                (void)runtime_.reload_permissions();
                std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
                if (agent != nullptr) {
                    agent->followup(parsed);
                }
            })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
    });
}

void HostRuntime::agentSteer(const SessionId& id, const nlohmann::json& message) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        const Message parsed = user_message_from_json(message, runtime_.root());
        if (!turns_.submit(id, [this, id, parsed]() {
                std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
                if (agent != nullptr) {
                    agent->steer(parsed);
                }
            })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
    });
}

void HostRuntime::agentInject(const SessionId& id, const nlohmann::json& context) {
    translate([&]() {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        ensureAgent(id);
        const ContextMessage parsed = context_from_json(context);
        if (!turns_.submit(id, [this, id, parsed]() {
                std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
                if (agent != nullptr) {
                    agent->inject(parsed);
                }
            })) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InternalError),
                                   "InboxFull"});
        }
    });
}

bool HostRuntime::agentCancel(const SessionId& id,
                              const std::optional<std::string>& reason) {
    (void)reason;
    return translate([&]() -> bool {
        if (!sessionExists(id)) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
        if (agent == nullptr) {
            return false;
        }
        const bool in_flight = agent->hasPendingWork();
        agent->cancel();
        return in_flight;
    });
}

std::string HostRuntime::agentStatus(const SessionId& id) {
    return translate([&]() -> std::string {
        std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(id);
        if (agent == nullptr) {
            if (!sessionExists(id)) {
                throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                       "UnknownSession"});
            }
            return "Idle";
        }
        return agent->status() == AgentStatus::Running ? "Running" : "Idle";
    });
}

bool HostRuntime::decidePermission(const std::string& request_id,
                                   protocol::PermissionAnswer decision,
                                   protocol::PermissionScope scope) {
    return translate([&]() -> bool {
        protocol::PermissionDecisionParams params;
        params.request_id = request_id;
        params.decision = decision;
        params.scope = scope;
        return broker_.onDecision(params);
    });
}

std::optional<SessionId> HostRuntime::permissionSession(const std::string& request_id) {
    return broker_.session_of(request_id);
}

nlohmann::json HostRuntime::listSkills() {
    return translate([&]() -> nlohmann::json { return skill_list_json(runtime_.skills()); });
}

nlohmann::json HostRuntime::showSkill(const std::string& name) {
    return translate([&]() -> nlohmann::json {
        const Skill* skill = runtime_.skills().find(name);
        if (skill == nullptr) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        return skill_show_json(*skill);
    });
}

nlohmann::json HostRuntime::mcpStatus() {
    return translate([&]() -> nlohmann::json { return mcp_status_json(runtime_.mcp_statuses()); });
}

nlohmann::json HostRuntime::listAgents(const nlohmann::json& params) {
    return translate([&]() -> nlohmann::json {
        if (!params.is_null() && !params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        std::optional<SessionId> session_id;
        if (params.is_object()) {
            for (auto it = params.begin(); it != params.end(); ++it) {
                if (it.key() != "session") {
                    throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                           "InvalidParams"});
                }
            }
            const auto it = params.find("session");
            if (it != params.end()) {
                if (!it->is_string() || it->get<std::string>().empty()) {
                    throw_mapped(
                        WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                  "InvalidParams"});
                }
                session_id = SessionId{it->get<std::string>()};
            }
        }
        std::shared_ptr<Session> session;
        if (session_id.has_value()) {
            session = runtime_.sessions().sessionPtr(*session_id);
        }
        return agent_list_json(runtime_.presets(), session.get());
    });
}

nlohmann::json HostRuntime::selectAgent(const nlohmann::json& params) {
    return translate([&]() -> nlohmann::json {
        if (!params.is_object()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        for (auto it = params.begin(); it != params.end(); ++it) {
            if (it.key() != "session" && it.key() != "agent") {
                throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                       "InvalidParams"});
            }
        }
        const auto session_it = params.find("session");
        const auto agent_it   = params.find("agent");
        if (session_it == params.end() || !session_it->is_string() ||
            session_it->get<std::string>().empty() || agent_it == params.end() ||
            !agent_it->is_string() || agent_it->get<std::string>().empty()) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        const SessionId   session_id{session_it->get<std::string>()};
        const std::string preset = agent_it->get<std::string>();
        std::shared_ptr<Session> session = runtime_.sessions().sessionPtr(session_id);

        ensureAgent(session_id);
        std::shared_ptr<AgentLoop> agent = runtime_.agents().findShared(session_id);
        if (agent == nullptr) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }

        AgentPresetRoster& roster = runtime_.presets();
        bool               mounted = true;
        try {
            (void)roster.leaf_for(agent->id());
        } catch (const UnknownAgent&) {
            mounted = false;
        }
        try {
            if (!mounted) {
                // The agent's live leaf is mounted lazily (spec 42's standing-mount
                // rule is not wired for fresh agents), so mount the session's
                // current composition before swapping it.
                const std::string current = fold_active_preset(*session);
                AgentContext      leaf_ctx{agent->id(), {}};
                roster.mount(leaf_ctx,
                             current.empty() ? std::optional<std::string>{preset}
                                             : std::optional<std::string>{current});
            }
            roster.select(*agent, preset);
        } catch (const CompositionFixed&) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::CompositionFixed),
                                   "CompositionFixed"});
        } catch (const PresetNotFound&) {
            throw_mapped(WireError{protocol::code_value(protocol::RpcCode::InvalidParams),
                                   "InvalidParams"});
        }
        return nlohmann::json{{"agent", preset}};
    });
}

bool HostRuntime::sessionExists(const SessionId& id) const {
    try {
        return runtime_.store().load(id).has_value();
    } catch (const std::exception&) {
        return false;
    }
}

std::vector<EventRecord> HostRuntime::readEvents(const SessionId& id, Sequence after,
                                                 std::size_t limit) {
    return translate([&]() -> std::vector<EventRecord> {
        if (!runtime_.store().load(id).has_value()) {
            throw_mapped(WireError{protocol::code_value(protocol::AppCode::UnknownSession),
                                   "UnknownSession"});
        }
        const std::size_t clamped =
            std::max<std::size_t>(1, std::min<std::size_t>(limit, kMaxReplayBatch));
        return runtime_.store().readAfter(id, after, clamped);
    });
}

Sequence HostRuntime::headSequence(const SessionId& id) const {
    return translate([&]() -> Sequence { return runtime_.store().headSequence(id); });
}

std::optional<Sequence> HostRuntime::resolveCursor(const SessionId& id,
                                                   const protocol::EventCursor& cursor) const {
    const std::optional<std::string> decoded = base64url_decode(cursor.value);
    if (!decoded.has_value()) {
        return std::nullopt;
    }
    const std::string& token = *decoded;
    if (token.rfind(kCursorPrefix, 0) != 0) {
        return std::nullopt;
    }
    const std::size_t separator = token.find(':', kCursorPrefix.size());
    if (separator == std::string::npos) {
        return std::nullopt;
    }
    if (token.substr(kCursorPrefix.size(), separator - kCursorPrefix.size()) != id.value) {
        return std::nullopt;
    }
    const std::string digits = token.substr(separator + 1);
    if (digits.empty()) {
        return std::nullopt;
    }
    Sequence sequence = 0;
    const char* begin = digits.data();
    const char* end = digits.data() + digits.size();
    const std::from_chars_result parsed = std::from_chars(begin, end, sequence);
    if (parsed.ec != std::errc{} || parsed.ptr != end || sequence < 0) {
        return std::nullopt;
    }

    Sequence head = 0;
    try {
        head = runtime_.store().headSequence(id);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (sequence > head) {
        return head;
    }
    return sequence;
}

protocol::EventCursor HostRuntime::cursorFor(const SessionId& id,
                                             Sequence sequence) const {
    const std::string token =
        std::string{kCursorPrefix} + id.value + ":" + std::to_string(sequence);
    return protocol::EventCursor{base64url_encode(token)};
}

HostRuntime::WireError HostRuntime::map_agent_error(const AgentError& error) noexcept {
    switch (error.code) {
        case AgentErrorCode::UnknownSession:
            return {protocol::code_value(protocol::AppCode::UnknownSession), "UnknownSession"};
        case AgentErrorCode::LeaseHeldByOther:
        case AgentErrorCode::LeaseLost:
            return {protocol::code_value(protocol::AppCode::LeaseLost), "LeaseLost"};
        case AgentErrorCode::StoreUnavailable:
            return {protocol::code_value(protocol::AppCode::StoreUnavailable), "StoreUnavailable"};
        case AgentErrorCode::InboxFull:
            return {protocol::code_value(protocol::RpcCode::InternalError), "InboxFull"};
        case AgentErrorCode::AgentDisposed:
            return {protocol::code_value(protocol::AppCode::SessionNotActive), "AgentDisposed"};
        case AgentErrorCode::StepLimitExceeded:
        case AgentErrorCode::ContextAssemblyFailed:
        case AgentErrorCode::CompactionFailed:
        case AgentErrorCode::ProviderFailed:
        case AgentErrorCode::DelegationDepthExceeded:
            return {protocol::code_value(protocol::RpcCode::InternalError),
                    std::string{agent_error_code_name(error.code)}};
        case AgentErrorCode::Cancelled:
            return {protocol::code_value(protocol::RpcCode::InternalError), "Cancelled"};
        case AgentErrorCode::None:
        case AgentErrorCode::Internal:
            return {protocol::code_value(protocol::RpcCode::InternalError), "Internal"};
    }
    return {protocol::code_value(protocol::RpcCode::InternalError), "Internal"};
}

HostRuntime::WireError HostRuntime::map_store_error(const std::exception& error) noexcept {
    if (dynamic_cast<const CheckpointUnavailableError*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::CheckpointUnavailable),
                "CheckpointUnavailable"};
    }
    if (dynamic_cast<const InvalidForkBoundary*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::InvalidForkBoundary),
                "InvalidForkBoundary"};
    }
    if (dynamic_cast<const UnknownSession*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::UnknownSession), "UnknownSession"};
    }
    if (dynamic_cast<const LeaseLost*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::LeaseLost), "LeaseLost"};
    }
    if (dynamic_cast<const DependentSessionError*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::DependentSession), "DependentSession"};
    }
    if (dynamic_cast<const PayloadTooLarge*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::PayloadTooLarge), "PayloadTooLarge"};
    }
    if (dynamic_cast<const CorruptionError*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::StoreUnavailable), "StoreUnavailable"};
    }
    if (dynamic_cast<const SchemaVersionError*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::StoreUnavailable), "StoreUnavailable"};
    }
    if (dynamic_cast<const StoreError*>(&error) != nullptr) {
        return {protocol::code_value(protocol::AppCode::StoreUnavailable), "StoreUnavailable"};
    }
    return {protocol::code_value(protocol::RpcCode::InternalError), "Internal"};
}

HostRuntime::WireError HostRuntime::map_registry_error(const RegistryError& error) noexcept {
    switch (error.code()) {
        case RegistryErrorCode::UnknownWorkspace:
            return {protocol::code_value(protocol::AppCode::UnknownWorkspace), "UnknownWorkspace"};
        case RegistryErrorCode::HostClaimed:
            return {protocol::code_value(protocol::RpcCode::InternalError), "HostClaimed"};
        case RegistryErrorCode::MutationInProgress:
            return {protocol::code_value(protocol::RpcCode::InternalError), "MutationInProgress"};
        case RegistryErrorCode::OpenFailed:
        case RegistryErrorCode::SchemaVersion:
        case RegistryErrorCode::Corrupt:
        case RegistryErrorCode::LockUnavailable:
        case RegistryErrorCode::Uninitialized:
        case RegistryErrorCode::DuplicatePath:
        case RegistryErrorCode::WorkspaceNotEmpty:
        case RegistryErrorCode::NotWriteLockHolder:
            return {protocol::code_value(protocol::AppCode::RegistryUnavailable),
                    "RegistryUnavailable"};
    }
    return {protocol::code_value(protocol::AppCode::RegistryUnavailable), "RegistryUnavailable"};
}

HostRuntime::WireError HostRuntime::map_workspace_error(WorkspaceRuntimeErrorCode code) noexcept {
    switch (code) {
        case WorkspaceRuntimeErrorCode::WorkspaceBusy:
            return {protocol::code_value(protocol::RpcCode::InvalidRequest), "AlreadyRunning"};
        case WorkspaceRuntimeErrorCode::WorkspaceMissing:
            return {protocol::code_value(protocol::AppCode::UnknownWorkspace), "UnknownWorkspace"};
        case WorkspaceRuntimeErrorCode::StoreUnavailable:
            return {protocol::code_value(protocol::AppCode::StoreUnavailable), "StoreUnavailable"};
        case WorkspaceRuntimeErrorCode::ProviderSetupFailed:
            return {protocol::code_value(protocol::RpcCode::InternalError), "ProviderSetupFailed"};
        case WorkspaceRuntimeErrorCode::Internal:
            return {protocol::code_value(protocol::RpcCode::InternalError), "Internal"};
    }
    return {protocol::code_value(protocol::RpcCode::InternalError), "Internal"};
}

void HostRuntime::throw_mapped(const WireError& error, nlohmann::json data) {
    if (!data.is_object()) {
        data = nlohmann::json::object();
    }
    data["kind"] = error.kind;
    throw protocol::RpcException(error.code, error.kind, std::move(data));
}

} // namespace ymh
