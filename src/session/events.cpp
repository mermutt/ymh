#include "ymh/session/events.hpp"

#include "ymh/core/text.hpp"

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ymh {
namespace {

using payload::AssistantChunkKind;
using payload::PermissionDecisionKind;
using payload::RenameOrigin;
using payload::SessionEndReason;
using payload::SubagentOutcome;
using payload::ToolOutcome;
using payload::TurnOrigin;

[[noreturn]] void reject_enum(std::string_view field, std::string_view value) {
    throw std::runtime_error("unknown " + std::string{field} + ": " + std::string{value});
}

bool source_is_default(const MessageSource& source, MessageSource::Kind kind) {
    MessageSource canonical;
    canonical.kind = kind;
    return source == canonical;
}

std::int64_t to_epoch_ms(std::chrono::system_clock::time_point point) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(point.time_since_epoch()).count();
}

std::chrono::system_clock::time_point from_epoch_ms(std::int64_t ms) {
    return std::chrono::system_clock::time_point{std::chrono::milliseconds{ms}};
}

SessionEndReason parse_session_end_reason(std::string_view value) {
    if (value == "deleted") {
        return SessionEndReason::Deleted;
    }
    if (value == "faulted") {
        return SessionEndReason::Faulted;
    }
    reject_enum("session end reason", value);
}

TurnOrigin parse_turn_origin(std::string_view value) {
    if (value == "user") {
        return TurnOrigin::User;
    }
    if (value == "steer") {
        return TurnOrigin::Steer;
    }
    if (value == "follow_up") {
        return TurnOrigin::FollowUp;
    }
    if (value == "injection") {
        return TurnOrigin::Injection;
    }
    if (value == "maintenance") {
        return TurnOrigin::Maintenance;
    }
    reject_enum("turn origin", value);
}

ToolOutcome parse_tool_outcome(std::string_view value) {
    if (value == "ok") {
        return ToolOutcome::Ok;
    }
    if (value == "error") {
        return ToolOutcome::Error;
    }
    if (value == "denied") {
        return ToolOutcome::Denied;
    }
    if (value == "cancelled") {
        return ToolOutcome::Cancelled;
    }
    reject_enum("tool outcome", value);
}

PermissionDecisionKind parse_permission_decision(std::string_view value) {
    if (value == "allow") {
        return PermissionDecisionKind::Allow;
    }
    if (value == "deny") {
        return PermissionDecisionKind::Deny;
    }
    if (value == "allow_always") {
        return PermissionDecisionKind::AllowAlways;
    }
    reject_enum("permission decision", value);
}

SubagentOutcome parse_subagent_outcome(std::string_view value) {
    if (value == "completed") {
        return SubagentOutcome::Completed;
    }
    if (value == "failed") {
        return SubagentOutcome::Failed;
    }
    if (value == "cancelled") {
        return SubagentOutcome::Cancelled;
    }
    reject_enum("subagent outcome", value);
}

AssistantChunkKind parse_chunk_kind(std::string_view value) {
    if (value == "text") {
        return AssistantChunkKind::Text;
    }
    if (value == "reasoning") {
        return AssistantChunkKind::Reasoning;
    }
    reject_enum("assistant chunk kind", value);
}

RenameOrigin parse_rename_origin(std::string_view value) {
    if (value == "user") {
        return RenameOrigin::User;
    }
    if (value == "auto") {
        return RenameOrigin::Auto;
    }
    reject_enum("rename origin", value);
}

payload::GoalOperation parse_goal_operation(std::string_view value) {
    if (value == "create") {
        return payload::GoalOperation::Create;
    }
    if (value == "edit") {
        return payload::GoalOperation::Edit;
    }
    if (value == "pause") {
        return payload::GoalOperation::Pause;
    }
    if (value == "resume") {
        return payload::GoalOperation::Resume;
    }
    if (value == "complete") {
        return payload::GoalOperation::Complete;
    }
    if (value == "block") {
        return payload::GoalOperation::Block;
    }
    if (value == "clear") {
        return payload::GoalOperation::Clear;
    }
    reject_enum("goal operation", value);
}

payload::CommandDoneKind parse_command_done_kind(std::string_view value) {
    if (value == "success") {
        return payload::CommandDoneKind::Success;
    }
    if (value == "error") {
        return payload::CommandDoneKind::Error;
    }
    reject_enum("command done kind", value);
}

std::string_view command_done_kind_name(payload::CommandDoneKind kind) noexcept {
    switch (kind) {
        case payload::CommandDoneKind::Success:
            return "success";
        case payload::CommandDoneKind::Error:
            return "error";
    }
    return {};
}

} // namespace

std::string_view session_end_reason_name(payload::SessionEndReason reason) noexcept {
    switch (reason) {
        case payload::SessionEndReason::Deleted:
            return "deleted";
        case payload::SessionEndReason::Faulted:
            return "faulted";
    }
    return {};
}

std::string_view turn_origin_name(payload::TurnOrigin origin) noexcept {
    switch (origin) {
        case payload::TurnOrigin::User:
            return "user";
        case payload::TurnOrigin::Steer:
            return "steer";
        case payload::TurnOrigin::FollowUp:
            return "follow_up";
        case payload::TurnOrigin::Injection:
            return "injection";
        case payload::TurnOrigin::Maintenance:
            return "maintenance";
    }
    return {};
}

std::string_view tool_outcome_name(payload::ToolOutcome outcome) noexcept {
    switch (outcome) {
        case payload::ToolOutcome::Ok:
            return "ok";
        case payload::ToolOutcome::Error:
            return "error";
        case payload::ToolOutcome::Denied:
            return "denied";
        case payload::ToolOutcome::Cancelled:
            return "cancelled";
    }
    return {};
}

std::string_view permission_decision_name(payload::PermissionDecisionKind decision) noexcept {
    switch (decision) {
        case payload::PermissionDecisionKind::Allow:
            return "allow";
        case payload::PermissionDecisionKind::Deny:
            return "deny";
        case payload::PermissionDecisionKind::AllowAlways:
            return "allow_always";
    }
    return {};
}

std::string_view subagent_outcome_name(payload::SubagentOutcome outcome) noexcept {
    switch (outcome) {
        case payload::SubagentOutcome::Completed:
            return "completed";
        case payload::SubagentOutcome::Failed:
            return "failed";
        case payload::SubagentOutcome::Cancelled:
            return "cancelled";
    }
    return {};
}

std::string_view assistant_chunk_kind_name(payload::AssistantChunkKind kind) noexcept {
    switch (kind) {
        case payload::AssistantChunkKind::Text:
            return "text";
        case payload::AssistantChunkKind::Reasoning:
            return "reasoning";
    }
    return {};
}

std::string_view rename_origin_name(payload::RenameOrigin origin) noexcept {
    switch (origin) {
        case payload::RenameOrigin::User:
            return "user";
        case payload::RenameOrigin::Auto:
            return "auto";
    }
    return {};
}

std::string_view goal_operation_name(payload::GoalOperation operation) noexcept {
    switch (operation) {
        case payload::GoalOperation::Create:
            return "create";
        case payload::GoalOperation::Edit:
            return "edit";
        case payload::GoalOperation::Pause:
            return "pause";
        case payload::GoalOperation::Resume:
            return "resume";
        case payload::GoalOperation::Complete:
            return "complete";
        case payload::GoalOperation::Block:
            return "block";
        case payload::GoalOperation::Clear:
            return "clear";
    }
    return {};
}

namespace payload {

void to_json(nlohmann::json& json, const SessionStarted& value) {
    json = nlohmann::json{
        {"model", value.model},
        {"server_profile", value.serverProfile},
        {"title", value.title},
    };
    if (!value.model_name.empty()) {
        json["model_name"] = value.model_name;
    }
}

void from_json(const nlohmann::json& json, SessionStarted& value) {
    value.model         = json.at("model").get<std::string>();
    value.model_name    = json.value("model_name", std::string{});
    value.serverProfile = json.at("server_profile").get<std::string>();
    value.title         = json.value("title", std::string{});
}

void to_json(nlohmann::json& json, const SessionEnded& value) {
    json = nlohmann::json{{"reason", std::string{session_end_reason_name(value.reason)}}};
}

void from_json(const nlohmann::json& json, SessionEnded& value) {
    value.reason = parse_session_end_reason(json.at("reason").get<std::string>());
}

void to_json(nlohmann::json& json, const TurnStarted& value) {
    json = nlohmann::json{
        {"turn", value.turn},
        {"origin", std::string{turn_origin_name(value.origin)}},
    };
}

void from_json(const nlohmann::json& json, TurnStarted& value) {
    value.turn   = json.at("turn").get<TurnId>();
    value.origin = parse_turn_origin(json.at("origin").get<std::string>());
}

void to_json(nlohmann::json& json, const TurnEnded& value) {
    json = nlohmann::json{{"turn", value.turn}};
    if (value.finish_reason.has_value() && *value.finish_reason != FinishReason::Stop) {
        json["finish_reason"] = std::string{to_string(*value.finish_reason)};
    }
}

void from_json(const nlohmann::json& json, TurnEnded& value) {
    value.turn = json.at("turn").get<TurnId>();
    if (json.contains("finish_reason") && !json.at("finish_reason").is_null()) {
        const auto reason = parse_finish_reason(json.at("finish_reason").get<std::string>());
        if (!reason.has_value()) {
            reject_enum("finish reason", json.at("finish_reason").get<std::string>());
        }
        value.finish_reason = *reason;
    } else {
        value.finish_reason = std::nullopt;
    }
}

void to_json(nlohmann::json& json, const TurnCancelled& value) {
    json = nlohmann::json{{"turn", value.turn}, {"reason", value.reason}};
}

void from_json(const nlohmann::json& json, TurnCancelled& value) {
    value.turn   = json.at("turn").get<TurnId>();
    value.reason = json.value("reason", std::string{});
}

void to_json(nlohmann::json& json, const TurnFailed& value) {
    json = nlohmann::json{
        {"turn", value.turn},
        {"code", value.code},
        {"message", value.message},
    };
}

void from_json(const nlohmann::json& json, TurnFailed& value) {
    value.turn    = json.at("turn").get<TurnId>();
    value.code    = json.value("code", std::string{});
    value.message = json.value("message", std::string{});
}

void to_json(nlohmann::json& json, const StepStarted& value) {
    json = nlohmann::json{{"turn", value.turn}, {"step", value.step}};
}

void from_json(const nlohmann::json& json, StepStarted& value) {
    value.turn = json.at("turn").get<TurnId>();
    value.step = json.at("step").get<StepId>();
}

void to_json(nlohmann::json& json, const StepEnded& value) {
    json = nlohmann::json{{"turn", value.turn}, {"step", value.step}};
}

void from_json(const nlohmann::json& json, StepEnded& value) {
    value.turn = json.at("turn").get<TurnId>();
    value.step = json.at("step").get<StepId>();
}

void to_json(nlohmann::json& json, const UserMessage& value) {
    json = nlohmann::json{{"id", value.id}, {"content", value.content}};
    if (!source_is_default(value.source, MessageSource::Kind::User)) {
        json["source"] = value.source;
    }
}

void from_json(const nlohmann::json& json, UserMessage& value) {
    value.id      = json.at("id").get<MessageId>();
    value.content = json.value("content", std::vector<ContentBlock>{});
    if (json.contains("source") && !json.at("source").is_null()) {
        value.source = json.at("source").get<MessageSource>();
    }
}

void to_json(nlohmann::json& json, const AssistantChunk& value) {
    json = nlohmann::json{
        {"message", value.message},
        {"index", value.index},
        {"text", value.text},
        {"kind", std::string{assistant_chunk_kind_name(value.kind)}},
    };
}

void from_json(const nlohmann::json& json, AssistantChunk& value) {
    value.message = json.at("message").get<MessageId>();
    value.index   = json.at("index").get<std::size_t>();
    value.text    = json.value("text", std::string{});
    value.kind    = parse_chunk_kind(json.at("kind").get<std::string>());
}

void to_json(nlohmann::json& json, const Notification& value) {
    json = nlohmann::json{{"message", value.message}};
}

void from_json(const nlohmann::json& json, Notification& value) {
    value.message = json.at("message").get<std::string>();
}

void to_json(nlohmann::json& json, const AssistantMessage& value) {
    json = nlohmann::json{{"id", value.id}, {"content", value.content}};
    if (value.usage.has_value()) {
        json["usage"] = *value.usage;
    }
    json["stream"] = value.stream;
    if (value.replay_state.has_value()) {
        json["replay_state"] = *value.replay_state;
    }
    if (!source_is_default(value.source, MessageSource::Kind::Model)) {
        json["source"] = value.source;
    }
}

void from_json(const nlohmann::json& json, AssistantMessage& value) {
    value.id      = json.at("id").get<MessageId>();
    value.content = json.value("content", std::vector<ContentBlock>{});
    if (json.contains("usage") && !json.at("usage").is_null()) {
        value.usage = json.at("usage").get<Usage>();
    } else {
        value.usage = std::nullopt;
    }
    value.stream = json.value("stream", std::vector<AssistantStreamRecord>{});
    if (json.contains("replay_state") && !json.at("replay_state").is_null()) {
        value.replay_state = json.at("replay_state").get<ReplayEnvelope>();
    } else {
        value.replay_state = std::nullopt;
    }
    if (json.contains("source") && !json.at("source").is_null()) {
        value.source = json.at("source").get<MessageSource>();
    }
}

void to_json(nlohmann::json& json, const AssistantAttempt& value) {
    json = nlohmann::json{
        {"turn", value.turn},
        {"step", value.step},
        {"stream", value.stream},
    };
}

void from_json(const nlohmann::json& json, AssistantAttempt& value) {
    value.turn   = json.at("turn").get<TurnId>();
    value.step   = json.at("step").get<StepId>();
    value.stream = json.value("stream", std::vector<AssistantStreamRecord>{});
}

void to_json(nlohmann::json& json, const ToolCall& value) {
    json = nlohmann::json{
        {"id", value.id},
        {"turn", value.turn},
        {"step", value.step},
        {"name", value.name},
        {"arguments", value.arguments},
        {"requested_at", to_epoch_ms(value.requestedAt)},
    };
}

void from_json(const nlohmann::json& json, ToolCall& value) {
    value.id          = json.at("id").get<ToolCallId>();
    value.turn        = json.at("turn").get<TurnId>();
    value.step        = json.at("step").get<StepId>();
    value.name        = json.value("name", std::string{});
    value.arguments   = json.value("arguments", nlohmann::json::object());
    value.requestedAt = from_epoch_ms(json.value("requested_at", std::int64_t{0}));
}

void to_json(nlohmann::json& json, const ToolResult& value) {
    // Legacy ring/tool-domain truncation has no exact count: it maps to
    // `Unknown` on the wire so `truncated` stays a derived boolean and no
    // durable signal is lost (40-output-retention.md §3.3, 40-I7).
    const OmittedKind kind = value.omitted_kind == OmittedKind::None && value.truncated
                                 ? OmittedKind::Unknown
                                 : value.omitted_kind;
    json = nlohmann::json{
        {"id", value.id},
        {"name", value.name},
        {"outcome", std::string{tool_outcome_name(value.outcome)}},
        {"output", sanitize_utf8(value.output)},
        {"truncated", kind != OmittedKind::None},
        {"omitted_kind", std::string{omitted_kind_name(kind)}},
        {"omitted_count", value.omitted_count},
        {"duration_ms", value.duration.count()},
    };
    if (value.error.has_value()) {
        json["error"] = sanitize_utf8(*value.error);
    }
    if (!source_is_default(value.source, MessageSource::Kind::Tool)) {
        json["source"] = value.source;
    }
    if (value.context != ContextFormed{}) {
        json["context"] = value.context;
    }
    if (value.sandbox.has_value()) {
        nlohmann::json sandbox{
            {"mode", value.sandbox->mode == SandboxMode::ReadOnly
                         ? "read-only"
                         : value.sandbox->mode == SandboxMode::WorkspaceWrite
                               ? "workspace-write"
                               : "danger-full-access"},
            {"denied", value.sandbox->denied},
        };
        if (value.sandbox->enforcement.has_value()) {
            sandbox["enforcement"] =
                *value.sandbox->enforcement == SandboxEnforcement::Full ? "full" : "partial";
        }
        json["sandbox"] = std::move(sandbox);
    }
    // Backward-compatible: an old reader ignores the key, and an old log (or a
    // text-only result) simply omits it.
    if (!value.images.empty()) {
        json["images"] = value.images;
    }
}

void from_json(const nlohmann::json& json, ToolResult& value) {
    value.id        = json.at("id").get<ToolCallId>();
    value.name      = json.value("name", std::string{});
    value.outcome   = parse_tool_outcome(json.at("outcome").get<std::string>());
    value.output    = json.value("output", std::string{});
    value.truncated = json.value("truncated", false);
    if (json.contains("omitted_kind") && !json.at("omitted_kind").is_null()) {
        value.omitted_kind = parse_omitted_kind(json.at("omitted_kind").get<std::string>());
    } else {
        value.omitted_kind = value.truncated ? OmittedKind::Unknown : OmittedKind::None;
    }
    value.truncated     = value.omitted_kind != OmittedKind::None;
    value.omitted_count = json.value("omitted_count", std::size_t{0});
    value.duration  = std::chrono::milliseconds{json.value("duration_ms", std::int64_t{0})};
    if (json.contains("error") && !json.at("error").is_null()) {
        value.error = json.at("error").get<std::string>();
    } else {
        value.error = std::nullopt;
    }
    if (json.contains("source") && !json.at("source").is_null()) {
        value.source = json.at("source").get<MessageSource>();
    }
    if (json.contains("context") && !json.at("context").is_null()) {
        value.context = json.at("context").get<ContextFormed>();
    }
    if (json.contains("sandbox") && json.at("sandbox").is_object()) {
        const nlohmann::json& sandbox = json.at("sandbox");
        SandboxFacts          facts;
        const std::string     mode = sandbox.value("mode", std::string{"workspace-write"});
        facts.mode = mode == "read-only"         ? SandboxMode::ReadOnly
                     : mode == "danger-full-access" ? SandboxMode::DangerFullAccess
                                                    : SandboxMode::WorkspaceWrite;
        if (sandbox.contains("enforcement") && sandbox.at("enforcement").is_string()) {
            facts.enforcement = sandbox.at("enforcement").get<std::string>() == "full"
                                    ? SandboxEnforcement::Full
                                    : SandboxEnforcement::Partial;
        }
        facts.denied = sandbox.value("denied", false);
        value.sandbox = facts;
    }
    value.images = json.value("images", std::vector<ContentBlock>{});
}

void to_json(nlohmann::json& json, const PermissionDecision& value) {
    json = nlohmann::json{
        {"call", value.call},
        {"decision", std::string{permission_decision_name(value.decision)}},
        {"reason", value.reason},
    };
}

void from_json(const nlohmann::json& json, PermissionDecision& value) {
    value.call     = json.at("call").get<ToolCallId>();
    value.decision = parse_permission_decision(json.at("decision").get<std::string>());
    value.reason   = json.value("reason", std::string{});
}

void to_json(nlohmann::json& json, const ContextInjected& value) {
    json = nlohmann::json{
        {"id", value.id},
        {"role", std::string{role_name(value.role)}},
        {"text", value.text},
    };
    if (!source_is_default(value.source, MessageSource::Kind::Plugin)) {
        json["source"] = value.source;
    }
    if (value.context != ContextFormed{}) {
        json["context"] = value.context;
    }
}

void from_json(const nlohmann::json& json, ContextInjected& value) {
    value.id   = json.at("id").get<MessageId>();
    const auto role = parse_role(json.at("role").get<std::string>());
    if (!role) {
        reject_enum("role", json.at("role").get<std::string>());
    }
    value.role = *role;
    value.text = json.value("text", std::string{});
    if (json.contains("source") && !json.at("source").is_null()) {
        value.source = json.at("source").get<MessageSource>();
    }
    if (json.contains("context") && !json.at("context").is_null()) {
        value.context = json.at("context").get<ContextFormed>();
    }
}

void to_json(nlohmann::json& json, const ContextCompaction& value) {
    json = nlohmann::json{
        {"boundary", value.boundary},
        {"summary", value.summary},
        {"token_estimate", value.tokenEstimate},
        {"model", value.model},
        {"created_at", to_epoch_ms(value.createdAt)},
        {"provider", value.provider},
        {"shadowed_start", value.shadowedStart},
        {"shadowed_end", value.shadowedEnd},
        {"shadowed_seqs", value.shadowedSeqs},
        {"shadowed_token_count", value.shadowedTokenCount},
    };
}

void from_json(const nlohmann::json& json, ContextCompaction& value) {
    value.boundary      = json.at("boundary").get<Sequence>();
    value.summary       = json.value("summary", std::string{});
    value.tokenEstimate = json.value("token_estimate", std::size_t{0});
    value.model         = json.value("model", std::string{});
    value.createdAt     = from_epoch_ms(json.value("created_at", std::int64_t{0}));
    value.provider      = json.value("provider", std::string{});
    value.shadowedStart = json.value("shadowed_start", Sequence{0});
    value.shadowedEnd   = json.value("shadowed_end", Sequence{0});
    value.shadowedSeqs  = json.value("shadowed_seqs", std::vector<Sequence>{});
    value.shadowedTokenCount = json.value("shadowed_token_count", std::uint64_t{0});
}

void to_json(nlohmann::json& json, const ContextPrune& value) {
    json = nlohmann::json{
        {"shadowed_start", value.shadowedStart},
        {"shadowed_end", value.shadowedEnd},
        {"shadowed_seqs", value.shadowedSeqs},
        {"shadowed_token_count", value.shadowedTokenCount},
    };
}

void from_json(const nlohmann::json& json, ContextPrune& value) {
    value.shadowedStart = json.value("shadowed_start", Sequence{0});
    value.shadowedEnd   = json.value("shadowed_end", Sequence{0});
    value.shadowedSeqs  = json.value("shadowed_seqs", std::vector<Sequence>{});
    value.shadowedTokenCount = json.value("shadowed_token_count", std::uint64_t{0});
}

void to_json(nlohmann::json& json, const TokenUsage& value) {
    json = nlohmann::json{{"usage", value.usage}};
    if (value.turn.has_value()) {
        json["turn"] = *value.turn;
    }
}

void from_json(const nlohmann::json& json, TokenUsage& value) {
    value.usage = json.at("usage").get<Usage>();
    if (json.contains("turn") && !json.at("turn").is_null()) {
        value.turn = json.at("turn").get<TurnId>();
    } else {
        value.turn = std::nullopt;
    }
}

void to_json(nlohmann::json& json, const SubagentSpawned& value) {
    json = nlohmann::json{{"subagent", value.subagent.value}, {"task", value.task}};
}

void from_json(const nlohmann::json& json, SubagentSpawned& value) {
    value.subagent.value = json.at("subagent").get<std::string>();
    value.task           = json.value("task", std::string{});
}

void to_json(nlohmann::json& json, const SubagentFanIn& value) {
    json = nlohmann::json{
        {"subagent", value.subagent.value},
        {"outcome", std::string{subagent_outcome_name(value.outcome)}},
        {"summary", value.summary},
    };
    if (value.notice_expected) {
        json["notice_expected"] = true;
    }
}

void from_json(const nlohmann::json& json, SubagentFanIn& value) {
    value.subagent.value = json.at("subagent").get<std::string>();
    value.outcome        = parse_subagent_outcome(json.at("outcome").get<std::string>());
    value.summary        = json.value("summary", std::string{});
    value.notice_expected = json.value("notice_expected", false);
}

void to_json(nlohmann::json& json, const SessionRenamed& value) {
    json = nlohmann::json{
        {"title", value.title},
        {"origin", std::string{rename_origin_name(value.origin)}},
    };
}

void from_json(const nlohmann::json& json, SessionRenamed& value) {
    value.title  = json.at("title").get<std::string>();
    value.origin = parse_rename_origin(json.at("origin").get<std::string>());
}

void to_json(nlohmann::json& json, const SandboxModeChanged& value) {
    json = nlohmann::json{{"mode", value.mode}, {"reason", value.reason}};
}

void from_json(const nlohmann::json& json, SandboxModeChanged& value) {
    value.mode   = json.value("mode", std::string{});
    value.reason = json.value("reason", std::string{});
}

void to_json(nlohmann::json& json, const ApprovalPolicyChanged& value) {
    json = nlohmann::json{{"policy", value.policy}};
}

void from_json(const nlohmann::json& json, ApprovalPolicyChanged& value) {
    value.policy = json.value("policy", std::string{"ask"});
}

void to_json(nlohmann::json& json, const PermissionPresetSelected& value) {
    json = nlohmann::json{{"preset", value.preset}};
}

void from_json(const nlohmann::json& json, PermissionPresetSelected& value) {
    value.preset = json.value("preset", std::string{});
}

void to_json(nlohmann::json& json, const PlanMode& value) {
    json = nlohmann::json{{"active", value.active}};
}

void from_json(const nlohmann::json& json, PlanMode& value) {
    value.active = json.value("active", false);
}

void to_json(nlohmann::json& json, const LlmRequestHeader& value) {
    json = nlohmann::json::object();
    json["turn"]       = value.turn;
    json["step"]       = value.step;
    json["session_id"] = value.session_id.value;
    if (value.purpose.has_value()) {
        json["purpose"] = std::string{call_purpose_name(*value.purpose)};
    }
    json["config"]              = value.config;
    json["system_prompt_digest"] = value.system_prompt_digest;
    if (value.system_prompt.has_value()) {
        json["system_prompt"] = *value.system_prompt;
    }
    json["tool_names"]          = value.tool_names;
    json["tool_schema_digests"] = value.tool_schema_digests;
    json["template_digest"]     = value.template_digest;
    json["starts_series"]       = value.starts_series;
}

void from_json(const nlohmann::json& json, LlmRequestHeader& value) {
    value = LlmRequestHeader{};
    value.turn       = json.value("turn", static_cast<TurnId>(0));
    value.step       = json.value("step", static_cast<StepId>(0));
    value.session_id = SessionId{json.value("session_id", std::string{})};
    if (json.contains("purpose")) {
        const std::string name = json.at("purpose").get<std::string>();
        const std::optional<CallPurpose> purpose = parse_call_purpose(name);
        if (!purpose.has_value()) {
            throw std::runtime_error{"unknown call purpose: " + name};
        }
        value.purpose = purpose;
    }
    value.config = json.at("config").get<LlmCallConfig>();
    value.system_prompt_digest = json.value("system_prompt_digest", std::string{});
    if (json.contains("system_prompt")) {
        value.system_prompt = json.at("system_prompt").get<std::string>();
    }
    value.tool_names = json.value("tool_names", std::vector<std::string>{});
    value.tool_schema_digests =
        json.value("tool_schema_digests", std::vector<std::string>{});
    value.template_digest = json.value("template_digest", std::string{});
    value.starts_series   = json.value("starts_series", true);
}

void to_json(nlohmann::json& json, const AgentPresetSelected& value) {
    json = nlohmann::json{{"agent_preset", value.agent_preset}};
}

void from_json(const nlohmann::json& json, AgentPresetSelected& value) {
    value.agent_preset = json.at("agent_preset").get<std::string>();
}

void to_json(nlohmann::json& json, const GoalChange& value) {
    json = nlohmann::json{
        {"operation", std::string{goal_operation_name(value.operation)}},
        {"rounds_started", value.rounds_started},
    };
    if (value.goal.has_value()) {
        json["goal"] = *value.goal;
    }
    if (value.cleared.has_value()) {
        json["cleared"] = *value.cleared;
    }
}

void from_json(const nlohmann::json& json, GoalChange& value) {
    value.operation = parse_goal_operation(json.at("operation").get<std::string>());
    value.rounds_started = json.value("rounds_started", std::uint32_t{0});
    if (json.contains("goal") && !json.at("goal").is_null()) {
        value.goal = json.at("goal").get<GoalSnapshot>();
    } else {
        value.goal = std::nullopt;
    }
    if (json.contains("cleared") && !json.at("cleared").is_null()) {
        value.cleared = json.at("cleared").get<GoalRef>();
    } else {
        value.cleared = std::nullopt;
    }
}

void to_json(nlohmann::json& json, const CommandRun& value) {
    json = nlohmann::json{
        {"command_id", value.command_id},
        {"name", value.name},
        {"source", std::string{command_source_name(value.source)}},
    };
    if (value.args.has_value()) {
        json["args"] = *value.args;
    }
}

void from_json(const nlohmann::json& json, CommandRun& value) {
    value.command_id = json.at("command_id").get<CommandId>();
    value.name       = json.at("name").get<std::string>();
    const std::string source = json.at("source").get<std::string>();
    const std::optional<CommandSource> parsed = parse_command_source(source);
    if (!parsed.has_value()) {
        reject_enum("command source", source);
    }
    value.source = *parsed;
    if (json.contains("args") && !json.at("args").is_null()) {
        value.args = json.at("args").get<std::string>();
    } else {
        value.args = std::nullopt;
    }
}

void to_json(nlohmann::json& json, const CommandDone& value) {
    json = nlohmann::json{
        {"command_id", value.command_id},
        {"kind", std::string{command_done_kind_name(value.kind)}},
    };
    if (value.text.has_value()) {
        json["text"] = *value.text;
    }
    if (value.source_event_seq.has_value()) {
        json["source_event_seq"] = *value.source_event_seq;
    }
}

void from_json(const nlohmann::json& json, CommandDone& value) {
    value.command_id = json.at("command_id").get<CommandId>();
    value.kind       = parse_command_done_kind(json.at("kind").get<std::string>());
    if (json.contains("text") && !json.at("text").is_null()) {
        value.text = json.at("text").get<std::string>();
    } else {
        value.text = std::nullopt;
    }
    if (json.contains("source_event_seq") && !json.at("source_event_seq").is_null()) {
        value.source_event_seq = json.at("source_event_seq").get<Sequence>();
    } else {
        value.source_event_seq = std::nullopt;
    }
}

void to_json(nlohmann::json& json, const JobChanged& value) {
    json = nlohmann::json{
        {"kind", value.kind},
        {"ordinal", value.ordinal},
        {"status", std::string{job_status_name(value.status)}},
        {"label", value.label},
    };
    if (value.owner.has_value()) {
        json["owner"] = value.owner->value;
    }
}

void from_json(const nlohmann::json& json, JobChanged& value) {
    if (json.contains("owner") && !json.at("owner").is_null()) {
        value.owner = AgentId{json.at("owner").get<std::string>()};
    } else {
        value.owner = std::nullopt;
    }
    value.kind    = json.at("kind").get<std::string>();
    value.ordinal = json.at("ordinal").get<std::uint64_t>();
    const std::string status = json.at("status").get<std::string>();
    const std::optional<JobStatus> parsed = parse_job_status(status);
    if (!parsed.has_value()) {
        reject_enum("job status", status);
    }
    value.status = *parsed;
    value.label  = json.at("label").get<std::string>();
}

void to_json(nlohmann::json& json, const SessionModelChanged& value) {
    json = nlohmann::json{{"model", value.model}, {"model_name", value.model_name}};
}

void from_json(const nlohmann::json& json, SessionModelChanged& value) {
    value.model      = json.value("model", std::string{});
    value.model_name = json.value("model_name", std::string{});
}

} // namespace payload

} // namespace ymh
