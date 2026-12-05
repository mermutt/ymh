#include "ymh/agent/watch_tool.hpp"

#include <chrono>
#include <string>
#include <utility>

#include "ymh/agent/watch_service.hpp"
#include "ymh/tools/tool_context.hpp"

namespace ymh {
namespace {

class WatchTool final : public Tool {
public:
    explicit WatchTool(WatchService& service) : service_(service) {}

    ToolSchema schema() const override {
        return ToolSchema{
            ToolName{"watch"},
            ToolVersion{1, 0},
            "Schedule a recurring prompt in a dedicated monitor session. Use it when the user asks "
            "you to check something periodically (for example new chat messages every 5 minutes). "
            "The registering session stays clean; the monitor receives the prompt and runs it as "
            "a new turn only when idle, skipping a busy tick. The registration survives daemon "
            "restarts. Call with stop=true to cancel. This only schedules prompts; it never sends "
            "messages or grants permissions.",
            nlohmann::json{
                {"type", "object"},
                {"properties",
                 nlohmann::json{
                     {"every",
                      nlohmann::json{
                          {"type", "string"},
                          {"description",
                           "Interval: 30s, 5m, 1h, or a bare seconds count (minimum 10s, "
                           "maximum 24h)."}}},
                     {"prompt",
                      nlohmann::json{
                          {"type", "string"},
                          {"description",
                           "The prompt to send to the monitor session each interval. State the "
                           "whole task, including any 'notify me, do not act without approval' "
                           "rules."}}},
                     {"label",
                      nlohmann::json{
                          {"type", "string"},
                          {"description",
                           "Optional short name for the dedicated monitor session, for example "
                           "'mchat'."}}},
                     {"stop",
                      nlohmann::json{
                          {"type", "boolean"},
                          {"description", "Stop the current watch for this session."}}}}},
                {"required", nlohmann::json::array()},
                {"additionalProperties", false}},
            false};
    }

    Task<ToolResult> execute(const ToolContext& context,
                             const ToolArguments& arguments) override {
        ToolResult result;
        result.id   = context.callId();
        result.name = "watch";

        const bool stop = arguments.value.value("stop", false);
        if (stop) {
            (void)service_.clear(context.sessionId());
            result.outcome = payload::ToolOutcome::Ok;
            result.output  = "watch stopped for this session";
            return Task<ToolResult>{std::move(result)};
        }

        const auto every = arguments.value.find("every");
        const auto prompt = arguments.value.find("prompt");
        if (every == arguments.value.end() || !every->is_string() ||
            prompt == arguments.value.end() || !prompt->is_string()) {
            throw ToolError{ToolErrorCode::InvalidArguments,
                            "watch requires string 'every' and 'prompt' arguments (or stop=true)"};
        }
        const std::optional<std::chrono::milliseconds> interval =
            parse_watch_interval(every->get<std::string>());
        if (!interval.has_value()) {
            throw ToolError{ToolErrorCode::InvalidArguments,
                            "every must be an interval such as 30s, 5m, 1h, or seconds "
                            "(minimum 10s, maximum 24h)"};
        }
        if (!service_.set(context.sessionId(), *interval, prompt->get<std::string>(),
                          arguments.value.value("label", std::string{}))) {
            throw ToolError{ToolErrorCode::InvalidArguments,
                            "watch could not register: check the interval and prompt (prompt must "
                            "be non-empty and at most 8 KiB) and that a monitor session can be "
                            "created"};
        }

        result.outcome = payload::ToolOutcome::Ok;
        const std::optional<WatchSpec> spec = service_.get(context.sessionId());
        if (spec.has_value()) {
            const std::string title =
                spec->label.empty() ? "watch" : "watch: " + spec->label;
            result.output =
                "watching in dedicated session " + spec->session.value + " (title '" + title +
                "') every " + format_watch_interval(*interval) +
                ". The parent session stays clean; notifications ring host-wide. Open that "
                "session to see proposals. Use watch(stop=true) here or there to cancel.";
        } else {
            result.output = "watching every " + format_watch_interval(*interval) +
                            "; the prompt runs in a dedicated session when idle.";
        }
        return Task<ToolResult>{std::move(result)};
    }

private:
    WatchService& service_;
};

} // namespace

std::unique_ptr<Tool> make_watch_tool(WatchService& service) {
    return std::make_unique<WatchTool>(service);
}

} // namespace ymh
