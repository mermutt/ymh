#include "ymh/ui/ui_event_adapter.hpp"

#include <utility>

#include "ymh/agent/message.hpp"
#include "ymh/session/events.hpp"
#include "ymh/ui/command_registry.hpp"
#include "ymh/ui/ui_render.hpp"

namespace ymh::ui {
namespace {

constexpr std::size_t kMaxAppliedEventIds = 8192;

std::string flatten_content(const std::vector<ContentBlock>& content) {
    std::string text;
    for (const ContentBlock& block : content) {
        std::string piece;
        if (block.kind == ContentBlockKind::Text) {
            if (block.text.empty()) {
                continue;
            }
            piece = block.text;
        } else if (block.kind == ContentBlockKind::Image) {
            // An image-bearing user message must not render blank; mirror the
            // `[image <media_type>]` marker `session_export` already uses.
            piece = block.media_type.empty() ? "[image]" : "[image " + block.media_type + "]";
        } else {
            continue;
        }
        if (!text.empty()) {
            text += '\n';
        }
        text += piece;
    }
    return text;
}

} // namespace

UiEventAdapter::UiEventAdapter(UiModel& model) : model_(model) {}

UiEventAdapter::UiEventAdapter(UiModel& model, UiController& controller)
    : model_(model) {
    (void)controller;
}

UiEventAdapter::~UiEventAdapter() = default;

void UiEventAdapter::set_state_provider(
    std::function<AgentState(const SessionId&)> provider) {
    state_provider_ = std::move(provider);
}

AgentState UiEventAdapter::project_state(const SessionId& session, const Event& event) const {
    if (state_provider_) {
        return state_provider_(session);
    }
    const auto previous = lastState_.find(session);
    const AgentState old = previous == lastState_.end() ? AgentState::Idle : previous->second;
    switch (event.type) {
        case EventType::TurnStarted:
        case EventType::StepStarted:
        case EventType::UserMessage:
            return AgentState::Thinking;
        case EventType::ToolCall:
            return AgentState::CallingTool;
        case EventType::ToolResult:
            return AgentState::Thinking;
        case EventType::TurnEnded:
        case EventType::TurnCancelled:
        case EventType::SessionEnded:
            return AgentState::Idle;
        case EventType::TurnFailed: {
            // 62-D4: a step hard-ceiling stop is recoverable, not a crash.
            const auto payload = event.payload.get<payload::TurnFailed>();
            return payload.code == "StepLimitExceeded" ? AgentState::Idle
                                                       : AgentState::Error;
        }
        case EventType::AssistantAttempt:
            return old;
        default:
            return old;
    }
}

std::vector<UiEvent> UiEventAdapter::adapt(const Event& event) const {
    std::vector<UiEvent> events;
    const SessionId session = event.session_id;

    switch (event.type) {
        case EventType::UserMessage: {
            const auto payload = event.payload.get<payload::UserMessage>();
            events.push_back(UiEvent{UserMessage{session, payload.id,
                                                 flatten_content(payload.content),
                                                 payload.source}});
            break;
        }
        case EventType::AssistantChunk: {
            const auto payload = event.payload.get<payload::AssistantChunk>();
            if (payload.text.empty()) {
                break;
            }
            if (startedMessages_.find(session) == startedMessages_.end() ||
                startedMessages_.at(session) != payload.message) {
                events.push_back(UiEvent{AssistantMessageStarted{session, payload.message}});
            }
            const bool reasoning =
                payload.kind == payload::AssistantChunkKind::Reasoning;
            events.push_back(
                UiEvent{AssistantTextDelta{session, payload.message, payload.text, reasoning}});
            break;
        }
        case EventType::AssistantMessage: {
            const auto payload = event.payload.get<payload::AssistantMessage>();
            events.push_back(UiEvent{AssistantMessageFinished{
                session, payload.id, flatten_content(payload.content), payload.usage,
                payload.source}});
            break;
        }
        case EventType::ToolCall: {
            const auto payload = event.payload.get<payload::ToolCall>();
            events.push_back(UiEvent{ToolStarted{session, payload.id, payload.name,
                                                 payload.arguments.dump()}});
            break;
        }
        case EventType::ToolResult: {
            const auto payload = event.payload.get<payload::ToolResult>();
            events.push_back(UiEvent{ToolFinished{session, payload.id, payload.name,
                                                  payload.outcome, payload.output,
                                                  payload.truncated, payload.error,
                                                  payload.source, payload.context}});
            break;
        }
        case EventType::ContextInjected: {
            const auto payload = event.payload.get<payload::ContextInjected>();
            events.push_back(UiEvent{ContextInjected{session, payload.id, payload.role,
                                                     payload.text, payload.source,
                                                     payload.context}});
            break;
        }
        case EventType::TokenUsage: {
            const auto payload = event.payload.get<payload::TokenUsage>();
            events.push_back(UiEvent{TokenUsageUpdated{session, payload.usage}});
            break;
        }
        case EventType::TurnFailed: {
            const auto payload = event.payload.get<payload::TurnFailed>();
            if (payload.code == "StepLimitExceeded") {
                events.push_back(UiEvent{StepLimitReached{session, payload.message}});
            } else {
                events.push_back(UiEvent{TurnFailedNotice{
                    session, payload.turn, payload.code, payload.message}});
            }
            break;
        }
        case EventType::SubagentSpawned: {
            const auto payload = event.payload.get<payload::SubagentSpawned>();
            events.push_back(
                UiEvent{SubagentSpawned{session, payload.subagent, payload.task}});
            break;
        }
        case EventType::SubagentFanIn: {
            const auto payload = event.payload.get<payload::SubagentFanIn>();
            AgentState state = AgentState::Idle;
            SubagentStatus status = SubagentStatus::Completed;
            if (payload.outcome == payload::SubagentOutcome::Failed) {
                state = AgentState::Error;
                status = SubagentStatus::Failed;
            } else if (payload.outcome == payload::SubagentOutcome::Cancelled) {
                state = AgentState::Idle;
                status = SubagentStatus::Cancelled;
            }
            events.push_back(UiEvent{
                SubagentUpdated{session, payload.subagent, payload.summary, state, status}});
            break;
        }
        case EventType::ContextCompaction: {
            const auto payload = event.payload.get<payload::ContextCompaction>();
            events.push_back(UiEvent{CompactionMarker{
                session, static_cast<std::uint64_t>(payload.boundary), payload.tokenEstimate,
                payload.model, payload.summary}});
            break;
        }
        case EventType::SessionRenamed: {
            const auto payload = event.payload.get<payload::SessionRenamed>();
            events.push_back(UiEvent{SessionTitleChanged{session, payload.title}});
            break;
        }
        case EventType::PlanMode: {
            const auto payload = event.payload.get<payload::PlanMode>();
            events.push_back(UiEvent{PlanModeChanged{session, payload.active}});
            break;
        }
        case EventType::SandboxModeChanged: {
            const auto payload = event.payload.get<payload::SandboxModeChanged>();
            events.push_back(UiEvent{SandboxModeChanged{session, payload.mode}});
            break;
        }
        case EventType::ApprovalPolicyChanged: {
            const auto payload = event.payload.get<payload::ApprovalPolicyChanged>();
            events.push_back(UiEvent{ApprovalPolicyChanged{session, payload.policy}});
            break;
        }
        case EventType::SessionModelChanged: {
            const auto payload = event.payload.get<payload::SessionModelChanged>();
            events.push_back(
                UiEvent{ModelChanged{session, payload.model, payload.model_name}});
            break;
        }
        case EventType::AssistantAttempt:
        case EventType::GoalChange:
        case EventType::CommandRun:
        case EventType::CommandDone:
        case EventType::JobChanged:
            break;
        default:
            break;
    }

    const auto previous = lastState_.find(session);
    const AgentState old = previous == lastState_.end() ? AgentState::Idle : previous->second;
    const AgentState next = project_state(session, event);
    if (next != old) {
        events.push_back(UiEvent{AgentStateChanged{session, old, next}});
    }
    return events;
}

void UiEventAdapter::applyAndMark(const UiEvent& event) {
    model_.apply(event);
    std::visit(
        [this](const auto& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, AgentStateChanged>) {
                model_.aggregate.recompute(model_.workspaces, model_.sessions);
                model_.aggregate.armOnEdge(e.oldState, e.newState);
                lastState_[e.session] = e.newState;
                model_.dirty.markAggregate();
            } else if constexpr (std::is_same_v<T, AssistantMessageStarted>) {
                startedMessages_[e.session] = e.message;
            }
        },
        event.value);
}

void UiEventAdapter::onEvent(const Event& event) {
    for (const UiEvent& adapted : adapt(event)) {
        applyAndMark(adapted);
    }
    for (const UiEvent& notice : adapt_maintenance(event)) {
        applyAndMark(notice);
    }
}

std::vector<UiEvent> UiEventAdapter::adapt_maintenance(const Event& event) {
    const SessionId session = event.session_id;
    std::vector<UiEvent> events;
    switch (event.type) {
        case EventType::TurnStarted: {
            const auto payload = event.payload.get<payload::TurnStarted>();
            if (payload.origin == payload::TurnOrigin::Maintenance) {
                MaintenanceState state;
                state.active = true;
                maintenance_[session] = state;
            }
            break;
        }
        case EventType::ContextCompaction: {
            const auto state = maintenance_.find(session);
            if (state == maintenance_.end() || !state->second.active) {
                break;
            }
            const auto payload = event.payload.get<payload::ContextCompaction>();
            state->second.sawCompaction = true;
            state->second.boundary      = static_cast<std::uint64_t>(payload.boundary);
            state->second.tokenEstimate = payload.tokenEstimate;
            state->second.model         = payload.model;
            break;
        }
        case EventType::TurnEnded:
        case EventType::TurnCancelled:
        case EventType::TurnFailed: {
            const auto state = maintenance_.find(session);
            if (state == maintenance_.end() || !state->second.active) {
                break;
            }
            CompactionOutcomeNotice notice;
            notice.session       = session;
            notice.boundary      = state->second.boundary;
            notice.tokenEstimate = state->second.tokenEstimate;
            notice.model         = state->second.model;
            if (event.type == EventType::TurnEnded) {
                notice.outcome = state->second.sawCompaction ? CompactionOutcome::Compacted
                                                             : CompactionOutcome::NotNeeded;
            } else if (event.type == EventType::TurnCancelled) {
                notice.outcome = CompactionOutcome::Cancelled;
                notice.reason  = event.payload.get<payload::TurnCancelled>().reason;
            } else {
                notice.outcome = CompactionOutcome::Failed;
                notice.reason  = event.payload.get<payload::TurnFailed>().message;
            }
            maintenance_.erase(state);
            events.push_back(UiEvent{notice});
            break;
        }
        case EventType::AssistantAttempt:
        case EventType::GoalChange:
        case EventType::CommandRun:
        case EventType::CommandDone:
        case EventType::JobChanged:
            break;
        default:
            break;
    }
    return events;
}

void UiEventAdapter::onSessionEnvelope(const protocol::SessionEnvelope& envelope) {
    onSessionEnvelope(model_.activeWorkspaceId, envelope);
}

void UiEventAdapter::onSessionEnvelope(const WorkspaceId& workspace,
                                       const protocol::SessionEnvelope& envelope) {
    if (envelope.session != envelope.event.session_id) {
        return;
    }
    if (!envelope.event.id.value.empty()) {
        auto& ids   = applied_event_ids_[envelope.session];
        auto& order = applied_event_order_[envelope.session];
        if (ids.find(envelope.event.id.value) != ids.end()) {
            return;
        }
        ids.insert(envelope.event.id.value);
        order.push_back(envelope.event.id.value);
        if (order.size() > kMaxAppliedEventIds) {
            ids.erase(order.front());
            order.pop_front();
        }
    }
    if (model_.sessions.find(envelope.session) == model_.sessions.end()) {
        model_.ensureSessionIn(workspace, envelope.session);
    }
    onEvent(envelope.event);
}

void UiEventAdapter::forget_session(const SessionId& id) {
    applied_event_ids_.erase(id);
    applied_event_order_.erase(id);
    // 73-D8: keep the model-level idempotency guard consistent with the 58-A10
    // adapter dedup reset, so re-entry after a pop can re-apply its events.
    const auto session = model_.sessions.find(id);
    if (session != model_.sessions.end()) {
        session->second.conversation.reset_dedup();
    }
}

void UiEventAdapter::force_idle(const SessionId& id) {
    const auto previous = lastState_.find(id);
    const AgentState old =
        previous == lastState_.end() ? AgentState::Idle : previous->second;
    if (old != AgentState::Idle) {
        // 77-D4b: apply the state change WITHOUT `applyAndMark`'s completion-flash
        // arming. An interrupted turn reconciled to Idle is not a completion, so
        // the open must not trigger the one-second aggregate flash (77 §10.1).
        model_.apply(UiEvent{AgentStateChanged{id, old, AgentState::Idle}});
        model_.aggregate.recompute(model_.workspaces, model_.sessions);
        model_.dirty.markAggregate();
    }
    lastState_[id] = AgentState::Idle;

    SessionUiState* state = model_.session(id);
    if (state == nullptr) {
        return;
    }
    // A daemon reporting a non-Running turn has no live direct child, so any
    // still-Running replay-derived child is stale.
    std::vector<SubagentView> children = state->subagents.agents;
    for (const SubagentView& child : children) {
        if (child.status != SubagentStatus::Running) {
            continue;
        }
        SubagentUpdated updated;
        updated.session = id;
        updated.subagent = child.id;
        updated.summary = child.summary;
        updated.state = child.state;
        updated.status = SubagentStatus::Cancelled;
        applyAndMark(UiEvent{std::move(updated)});
    }
}

void UiEventAdapter::onPermissionRequest(const SessionId& session,
                                         const PermissionRequestId& id,
                                         const PermissionRequest& request) {
    PermissionRequested requested;
    requested.session = session;
    requested.request = id;
    requested.tool = request.tool;
    requested.summary = summarize_tool_arguments(request.tool, request.arguments.dump());
    requested.force_ask = request.force_ask;
    applyAndMark(UiEvent{std::move(requested)});

    const auto previous = lastState_.find(session);
    const AgentState old = previous == lastState_.end() ? AgentState::Idle : previous->second;
    if (old != AgentState::WaitingForPermission) {
        applyAndMark(UiEvent{AgentStateChanged{session, old, AgentState::WaitingForPermission}});
    }
}

void UiEventAdapter::onPermissionRequest(const WorkspaceId& workspace,
                                         const protocol::PermissionRequest& request) {
    if (model_.sessions.find(request.session) == model_.sessions.end()) {
        model_.ensureSessionIn(workspace, request.session);
    }
    const PermissionRequestId id{request.request_id};
    PermissionRequested requested;
    requested.session = request.session;
    requested.request = id;
    requested.tool = request.tool;
    requested.summary = request.summary.empty()
                            ? summarize_tool_arguments(request.tool, request.arguments.dump())
                            : request.summary;
    requested.force_ask = request.force_ask;
    requested.add_root = request.add_root;
    applyAndMark(UiEvent{std::move(requested)});

    const auto previous = lastState_.find(request.session);
    const AgentState old = previous == lastState_.end() ? AgentState::Idle : previous->second;
    if (old != AgentState::WaitingForPermission) {
        applyAndMark(
            UiEvent{AgentStateChanged{request.session, old, AgentState::WaitingForPermission}});
    }
}

void UiEventAdapter::onPermissionResolved(const SessionId& session,
                                          const PermissionRequestId& id,
                                          payload::PermissionDecisionKind decision) {
    // 95-D6b: the state transition needs BOTH an open matching dialog and a
    // session still WaitingForPermission. A duplicate or late notice is then a
    // pure no-op for agent state (95-I4/95-I8).
    const bool was_open = model_.permission_dialog_open_for(session, id);
    const auto state = lastState_.find(session);
    const bool waiting =
        state != lastState_.end() && state->second == AgentState::WaitingForPermission;
    applyAndMark(UiEvent{PermissionResolved{session, id, decision}});
    if (was_open && waiting) {
        applyAndMark(UiEvent{AgentStateChanged{session, AgentState::WaitingForPermission,
                                               AgentState::Thinking}});
    }
}

void UiEventAdapter::onWorkspaceEvent(const WorkspaceEvent& event) {
    model_.apply(event);
}

void UiEventAdapter::onHostNotice(const WorkspaceId& workspace,
                                  const protocol::HostNotice& notice) {
    switch (notice.kind) {
        case protocol::HostNoticeKind::SessionCreated: {
            WorkspaceEvent event;
            event.workspace = workspace;
            event.kind = WorkspaceEventKind::SessionOpened;
            event.session = notice.session;
            model_.apply(event);
            break;
        }
        case protocol::HostNoticeKind::SessionClosed: {
            WorkspaceEvent event;
            event.workspace = workspace;
            event.kind = WorkspaceEventKind::SessionClosed;
            event.session = notice.session;
            model_.apply(event);
            break;
        }
        case protocol::HostNoticeKind::DaemonShuttingDown: {
            WorkspaceEvent event;
            event.workspace = workspace;
            event.kind = WorkspaceEventKind::DaemonStopping;
            model_.apply(event);
            break;
        }
        case protocol::HostNoticeKind::LeaseLost: {
            if (notice.session.has_value()) {
                model_.setSessionReadOnly(*notice.session, true);
            }
            break;
        }
        case protocol::HostNoticeKind::McpServerStatus: {
            model_.setMcpStatus(notice.detail);
            break;
        }
        case protocol::HostNoticeKind::ReplayComplete:
            // 77-D4a: handled by `SupervisorApp::handle_sink_notice` before the
            // adapter is consulted; a no-op here keeps `-Wswitch -Werror` clean.
            break;
        case protocol::HostNoticeKind::Notification:
            // Attention is rendered by `SupervisorApp::handle_sink_notice`; it
            // is not conversation state.
            break;
        case protocol::HostNoticeKind::HandoffResult: {
            if (notice.session.has_value()) {
                if (SessionUiState* state = model_.session(*notice.session); state != nullptr) {
                    append_system_entry(model_, *state, notice.detail);
                    break;
                }
            }
            model_.pushNotice(notice.detail);
            model_.dirty.markAggregate();
            break;
        }
        case protocol::HostNoticeKind::LinkDropped:
            // 87-D3/L3: the daemon is closing this handshaked connection; the
            // `Dead` transition and its 69-channel diagnostic are surfaced by
            // `SupervisorConnection`/`handle_sink_notice`, so the adapter is a
            // no-op here (keeps the exhaustive `-Wswitch -Werror` switch total).
            break;
    }
}

void UiEventAdapter::onTick(std::chrono::steady_clock::time_point now,
                            std::chrono::milliseconds delta) {
    const FlashPhase before = model_.aggregate.flash.phase;
    model_.aggregate.flash.tick(delta);
    const bool spinner_changed = model_.advance_spinner(now);
    if (model_.aggregate.flash.phase != before || spinner_changed) {
        model_.dirty.markAggregate();
    }
}

} // namespace ymh::ui
