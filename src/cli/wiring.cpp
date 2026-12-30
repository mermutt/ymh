#include "ymh/cli/wiring.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ymh/core/logging.hpp"

namespace ymh {
namespace {

PolicyVerdict parse_verdict(std::string_view value, std::string_view key) {
    if (value == "allow") {
        return PolicyVerdict::Allow;
    }
    if (value == "ask") {
        return PolicyVerdict::Ask;
    }
    if (value == "deny") {
        return PolicyVerdict::Deny;
    }
    throw ConfigError("[permissions]." + std::string{key} +
                      " must be one of: allow, ask, deny (got '" + std::string{value} + "')");
}

void add_rule(PermissionConfig& config,
              std::string_view tool,
              PolicyVerdict verdict,
              std::string_view id) {
    PolicyRule rule;
    rule.tool   = std::string{tool};
    rule.effect = verdict;
    rule.layer  = PolicyRule::Layer::Global;
    rule.id     = std::string{id};
    config.rules.push_back(std::move(rule));
}

// 75-D1: emit the assumed-window WARN exactly once per process. `warned` is a
// function-local static, thread-safe via std::call_once; each daemon is its own
// process, so this fires once per daemon and not on a config reload.
void warn_assumed_window_once(std::size_t assumed) {
    static std::once_flag warned;
    std::call_once(warned, [assumed]() {
        category_logger(LogCategory::Agent)
            .warn("context window unknown; assuming " + std::to_string(assumed) +
                  " tokens (override via llm.models.<name>.context_window or "
                  "agent.compaction.context_window_tokens)");
    });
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

} // namespace

BootId mint_boot_id() { return BootId{generate_uuid_v4()}; }

HostBootId to_host_boot_id(const BootId& boot_id) { return HostBootId{boot_id.value}; }

BootId to_boot_id(const HostBootId& boot_id) { return BootId{boot_id.value}; }

protocol::HostBootId to_protocol_boot_id(const HostBootId& boot_id) {
    return protocol::HostBootId{boot_id.value};
}

std::string default_system_prompt() {
    return "You are ymh, a terminal coding agent. Inspect and modify the workspace with the "
           "provided tools. Prefer reading files before editing them. Be concise and never "
           "invent tool output. You may issue multiple independent tool calls in one response; "
           "they run in parallel when safe. For edits, use `edit_file` for one targeted "
           "replacement, `multi_edit` for several replacements in one file, and `apply_patch` "
           "for a multi-hunk structural change. Use shell, `sed`, or Python for computed or bulk "
           "transformations, not for ordinary edits.";
}

std::string default_plan_section() {
    return
        "You are in plan mode. Stay in plan mode until exit_plan_mode succeeds or the user "
        "switches the session mode. Imperative language to implement changes means plan the "
        "implementation, not execute it. A user's conversational agreement \u2014 including an "
        "answer confirming something you asked \u2014 approves nothing and does not end plan mode; "
        "fold the confirmed decision into the plan and submit it through exit_plan_mode.\n\n"
        "Explore first. Use non-mutating reads, searches, static analysis, and checks to ground "
        "the plan in the actual repository. Do not edit or write files, change configuration, "
        "run formatters or code generation that rewrites tracked files, commit, or otherwise "
        "carry out the plan. Prefer existing functions and patterns over new machinery.\n\n"
        "The tool catalog stays the same across modes for request-cache stability. These "
        "plan-mode rules override any later tool description or guidance that suggests using "
        "mutation tools; those tools remain listed to keep the tool catalog unchanged.\n\n"
        "Resolve discoverable facts by inspection. Ask the user only about choices that are "
        "theirs to make or material ambiguity that inspection cannot answer; do not ask where "
        "code lives or how current behavior works when you can find out.\n\n"
        "Make the plan decision-complete: state the goal and success criteria; group "
        "implementation changes by subsystem; identify public API, schema, and data-flow "
        "changes; cover edge cases, failure modes, tests, acceptance criteria, and explicit "
        "assumptions. Keep it concise enough to review but detailed enough that another "
        "engineer can implement it without making design decisions.\n\n"
        "When ready, call exit_plan_mode with the complete plan markdown, starting with a # "
        "title. Make exit_plan_mode the only and final tool call in that assistant response: it "
        "presents the plan for approval, and implementation begins only in a later step after "
        "approval. Do not paste the final plan as a plain reply or ask \"should I proceed?\" "
        "through prose. If review rejects it, incorporate the feedback and present again. If the "
        "review channel is unavailable or aborted, stay in plan mode and ask the user to switch "
        "modes manually; do not proceed with implementation. The user may leave plan mode with "
        "/plan off.";
}

LLMProviderConfig to_provider_config(const ResolvedEndpoint& endpoint,
                                     const ModelProfile&     profile) {
    LLMProviderConfig provider;
    provider.provider     = endpoint.provider;
    provider.base_url     = endpoint.base_url;
    provider.api_key_env  = endpoint.api_key_env;
    provider.api_key      = endpoint.api_key;
    provider.headers      = endpoint.headers;
    provider.connect_timeout = endpoint.connect_timeout;
    provider.idle_timeout    = endpoint.idle_timeout;
    provider.request_timeout = endpoint.request_timeout;
    provider.retry.max_attempts      = endpoint.retry.max_attempts;
    provider.retry.base_delay        = endpoint.retry.base_delay;
    provider.retry.max_delay         = endpoint.retry.max_delay;
    provider.retry.jitter            = endpoint.retry.jitter;
    provider.retry.honor_retry_after = endpoint.retry.honor_retry_after;
    provider.retry.total_timeout     = endpoint.retry.total_timeout;
    provider.profile = profile;
    return provider;
}

LLMProviderConfig to_provider_config(const Config& config) {
    const ResolvedModel resolved = resolve_model(config);
    LLMProviderConfig   provider = to_provider_config(resolved.endpoint, resolved.profile);
    provider.model               = resolved.model_id;
    return provider;
}

PermissionConfig to_permission_config(const Config& config) {
    PermissionConfig permissions;

    // 114-D1: `permissions.timeout_ms == 0` removes the Ask deadline; the
    // broker/gate then wait for a human decision (or cancellation).
    permissions.permission_timeout =
        std::chrono::milliseconds{config.permissions.timeout_ms};

    const PolicyVerdict            default_verdict =
        parse_verdict(config.permissions.default_verdict, "default");
    const PermissionPresetSettings baseline = deployment_permission_baseline(config);
    // 52-I11/FIX-5: `baseline.approval == "never"` (the `danger-full-access`
    // preset) is a deliberate deployment-level escape hatch, not a session
    // narrowing. `permissions.default_preset`/`permissions.presets` are
    // global-layer only (52-D15), so a workspace/cloned repo cannot reach this
    // switch; the sandbox dimension is still clamped by `effective_sandbox_mode`.
    const bool master = default_verdict == PolicyVerdict::Allow || baseline.approval == "never";
    permissions.default_verdict = master ? PolicyVerdict::Allow : default_verdict;

    const PolicyVerdict read =
        master ? PolicyVerdict::Allow : parse_verdict(config.permissions.read, "read");
    const PolicyVerdict write =
        master ? PolicyVerdict::Allow : parse_verdict(config.permissions.write, "write");
    const PolicyVerdict shell =
        master ? PolicyVerdict::Allow : parse_verdict(config.permissions.shell, "shell");
    const PolicyVerdict notify =
        master ? PolicyVerdict::Allow : parse_verdict(config.permissions.notify, "notify");

    add_rule(permissions, "read_file", read, "default.read_file");
    add_rule(permissions, "read_image", read, "default.read_image");
    add_rule(permissions, "grep", read, "default.grep");
    add_rule(permissions, "glob", read, "default.glob");
    add_rule(permissions, "write_file", write, "default.write_file");
    add_rule(permissions, "edit_file", write, "default.edit_file");
    add_rule(permissions, "multi_edit", write, "default.multi_edit");
    add_rule(permissions, "apply_patch", write, "default.apply_patch");
    add_rule(permissions, "shell", shell, "default.shell");
    add_rule(permissions, "notify", notify, "default.notify");

    for (const McpServerSettings& server : config.mcp.servers) {
        if (!server.enabled || server.id.empty()) {
            continue;
        }
        ToolDefault fallback;
        fallback.prefix = "mcp." + server.id + ".";
        const PolicyVerdict implicit_mcp =
            default_verdict == PolicyVerdict::Deny ? PolicyVerdict::Deny
                                                   : PolicyVerdict::Allow;
        fallback.verdict =
            master ? PolicyVerdict::Allow
                   : (server.default_verdict.has_value()
                          ? parse_verdict(*server.default_verdict, "mcp.default_verdict")
                          : implicit_mcp);
        fallback.id = "mcp." + server.id + ".default";
        permissions.tool_defaults.push_back(std::move(fallback));
    }

    for (const PermissionRuleSettings& settings : config.permissions.rules) {
        PolicyRule rule;
        rule.tool    = settings.tool.value_or("");
        rule.path    = settings.path.value_or("");
        rule.command = settings.command.value_or("");
        rule.effect  = parse_verdict(settings.effect, "rules.effect");
        rule.layer   = PolicyRule::Layer::Project;
        rule.id      = settings.id;
        permissions.rules.push_back(std::move(rule));
    }
    return permissions;
}

McpConfig to_mcp_config(const Config& config) {
    McpConfig mcp;
    mcp.enabled = config.mcp.enabled;
    mcp.max_servers = config.mcp.max_servers;
    mcp.max_inflight_calls_per_server = config.mcp.max_inflight_calls_per_server;
    mcp.startup_deadline = std::chrono::milliseconds{config.mcp.startup_deadline_ms};
    mcp.handshake_timeout = std::chrono::milliseconds{config.mcp.handshake_timeout_ms};
    mcp.list_timeout = std::chrono::milliseconds{config.mcp.list_timeout_ms};
    mcp.list_max_pages = config.mcp.list_max_pages;
    mcp.reconnect_max_attempts = config.mcp.reconnect_max_attempts;
    mcp.reconnect_initial_backoff =
        std::chrono::milliseconds{config.mcp.reconnect_initial_backoff_ms};
    mcp.reconnect_max_backoff =
        std::chrono::milliseconds{config.mcp.reconnect_max_backoff_ms};
    mcp.reconnect_jitter = config.mcp.reconnect_jitter;
    mcp.reconnect_stable_window =
        std::chrono::milliseconds{config.mcp.reconnect_stable_window_ms};
    mcp.ping_interval = std::chrono::milliseconds{config.mcp.ping_interval_ms};
    mcp.shutdown_grace = std::chrono::milliseconds{config.mcp.shutdown_grace_ms};
    mcp.max_frame_bytes = config.mcp.max_frame_bytes;
    mcp.allow_network_servers = config.mcp.allow_network_servers;
    mcp.log_child_stderr = config.mcp.log_child_stderr;
    if (mcp.max_frame_bytes > protocol::TransportLimits{}.max_frame_bytes) {
        throw ConfigError(
            "[mcp].max_frame_bytes must be <= protocol::TransportLimits::max_frame_bytes");
    }

    for (const McpServerSettings& settings : config.mcp.servers) {
        McpServerConfig server;
        server.id.value = settings.id;
        server.enabled = settings.enabled;
        server.required = settings.required;
        const std::optional<McpTransportKind> transport =
            parse_mcp_transport(settings.transport);
        if (!transport.has_value()) {
            throw ConfigError("[mcp.server].transport must be one of: stdio, http_sse (got '" +
                              settings.transport + "')");
        }
        server.transport = *transport;
        server.command = settings.command;
        server.args = settings.args;
        server.env = settings.env;
        server.cwd = settings.cwd;
        server.url = settings.url;
        server.header_env = settings.header_env;
        server.oauth.enabled = settings.oauth.enabled;
        server.oauth.client_id = settings.oauth.client_id;
        server.oauth.client_secret = settings.oauth.client_secret;
        server.oauth.client_secret_env = settings.oauth.client_secret_env;
        server.oauth.callback_port = settings.oauth.callback_port;
        server.oauth.auth_server_metadata_url = settings.oauth.auth_server_metadata_url;
        server.oauth.scopes = settings.oauth.scopes;
        server.protocol_version = settings.protocol_version;
        server.allowed_tools = settings.allowed_tools;
        server.denied_tools = settings.denied_tools;
        server.default_verdict =
            settings.default_verdict.has_value()
                ? parse_verdict(*settings.default_verdict, "mcp.default_verdict")
                : PolicyVerdict::Allow;
        server.call_timeout = std::chrono::milliseconds{settings.call_timeout_ms};
        server.max_result_bytes = settings.max_result_bytes;
        mcp.servers.push_back(std::move(server));
    }
    return mcp;
}

SkillCatalogConfig to_skill_catalog_config(const Config& config) {
    SkillCatalogConfig skills;
    skills.enabled               = config.skills.enabled;
    skills.expose_workspace      = config.skills.expose_workspace;
    skills.max_skills            = config.skills.max_skills;
    skills.max_skill_bytes       = config.skills.max_skill_bytes;
    skills.max_description_bytes = config.skills.max_description_bytes;
    skills.max_index_bytes       = config.skills.max_index_bytes;
    skills.max_frontmatter_bytes = config.skills.max_frontmatter_bytes;
    return skills;
}

AgentConfig to_agent_config(const Config& config) {
    const ResolvedModel resolved = resolve_model(config);
    AgentConfig agent;
    agent.provider    = resolved.endpoint.provider;
    agent.model       = resolved.model_id;
    agent.endpoint    = resolved.endpoint.name;
    agent.model_name  = resolved.model_name;
    agent.max_steps   = config.agent.max_steps;
    agent.max_segments = config.agent.max_segments;
    agent.max_turn_steps = config.agent.max_turn_steps;
    agent.sandbox     = effective_sandbox_mode(config);
    agent.allow_partial_auto_approve = config.sandbox.allow_partial_auto_approve;
    agent.require_full_enforcement   = config.sandbox.require_full_enforcement;
    agent.persist_prompt_text = config.session.persist_prompt_text;
    agent.system_prompt =
        config.agent.system_prompt.empty() ? default_system_prompt() : config.agent.system_prompt;
    agent.plan_section =
        config.agent.plan_section.empty() ? default_plan_section() : config.agent.plan_section;

    agent.profile             = resolved.profile;
    const bool has_profile    = !resolved.profile.id.empty();

    if (config.agent.reasoning_effort.has_value()) {
        agent.parameters.reasoning_effort = config.agent.reasoning_effort;
    } else if (resolved.reasoning_effort.has_value()) {
        agent.parameters.reasoning_effort = resolved.reasoning_effort;
    }
    if (resolved.max_tokens.has_value()) {
        agent.parameters.max_output_tokens = resolved.max_tokens;
    }
    if (resolved.temperature.has_value()) {
        agent.parameters.temperature = resolved.temperature;
    } else if (has_profile) {
        agent.parameters.temperature = resolved.profile.temperature;
    }
    if (resolved.top_p.has_value()) {
        agent.parameters.top_p = resolved.top_p;
    } else if (has_profile) {
        agent.parameters.top_p = resolved.profile.top_p;
    }
    if (resolved.top_k.has_value()) {
        agent.parameters.top_k = resolved.top_k;
    } else if (has_profile) {
        agent.parameters.top_k = resolved.profile.top_k;
    }
    if (resolved.tool_choice.has_value()) {
        agent.parameters.tool_choice = resolved.tool_choice;
    }
    if (!resolved.stop.empty()) {
        agent.parameters.stop = resolved.stop;
    }
    if (resolved.seed.has_value()) {
        agent.parameters.seed = resolved.seed;
    }
    return agent;
}

CompactionPolicy to_compaction_policy(const Config& config) {
    const ResolvedModel       resolved = resolve_model(config);
    const CompactionSettings& settings = config.agent.compaction;
    CompactionPolicy          policy;
    policy.provider                = resolved.endpoint.provider;
    policy.threshold_tokens        = settings.threshold_tokens;
    policy.threshold_ratio         = settings.threshold_ratio;
    policy.context_window_tokens   = resolved.context_window.value_or(settings.context_window_tokens);
    policy.reserve_output_tokens   = settings.reserve_output_tokens;
    policy.keep_recent_turns       = settings.keep_recent_turns;
    policy.min_prefix_messages     = settings.min_prefix_messages;
    policy.max_summary_tokens      = settings.max_summary_tokens;
    policy.max_summary_bytes       = settings.max_summary_bytes;
    policy.summarizer_model        = settings.summarizer_model;
    policy.max_compactions_per_turn = settings.max_compactions_per_turn;
    policy.retry_on_context_length = settings.retry_on_context_length;

    if (policy.max_summary_bytes > PersistenceConfig{}.max_payload_bytes) {
        throw ConfigError(
            "[agent.compaction].max_summary_bytes must be <= PersistenceConfig::max_payload_bytes");
    }

    // 75-D1: default the window; warn once, naming both override sites.
    if (policy.context_window_tokens == 0) {
        policy.context_window_tokens = kDefaultContextWindowTokens;
        warn_assumed_window_once(policy.context_window_tokens);
    }
    // 75-D2: the reserve must cover the advertised generation cap.
    if (resolved.max_tokens.has_value() && *resolved.max_tokens > 0) {
        policy.reserve_output_tokens = std::max(
            policy.reserve_output_tokens, static_cast<std::size_t>(*resolved.max_tokens));
    }
    // 75-D4 (3): threshold_ratio is read without a range check; reject garbage
    // before it reaches effective_threshold_tokens().
    if (!std::isfinite(policy.threshold_ratio) || policy.threshold_ratio <= 0.0 ||
        policy.threshold_ratio > 1.0) {
        throw ConfigError("agent.compaction.threshold_ratio (" +
                          std::to_string(policy.threshold_ratio) +
                          ") must be finite and in (0, 1]");
    }
    // 75-D4 (4): a window below the hard minimum fails loudly, never silently.
    if (policy.context_window_tokens < kMinContextWindowTokens) {
        throw ConfigError("agent.compaction.context_window_tokens (" +
                          std::to_string(policy.context_window_tokens) +
                          ") is below the minimum " +
                          std::to_string(kMinContextWindowTokens));
    }
    // 75-D4 (5): bound the reserve to half the window; keep compaction enabled.
    if (policy.context_window_tokens <= policy.reserve_output_tokens) {
        std::string warning = "compaction reserve clamped: reserve_output_tokens (" +
                              std::to_string(policy.reserve_output_tokens) +
                              ") >= context_window_tokens (" +
                              std::to_string(policy.context_window_tokens) + "); using " +
                              std::to_string(policy.context_window_tokens / 2);
        if (resolved.max_tokens.has_value() &&
            static_cast<std::size_t>(*resolved.max_tokens) >= policy.context_window_tokens) {
            warning += "; the clamped reserve no longer covers max_tokens (" +
                       std::to_string(*resolved.max_tokens) +
                       "): raise context_window_tokens or lower max_tokens";
        }
        category_logger(LogCategory::Agent).warn(warning);
        policy.reserve_output_tokens = policy.context_window_tokens / 2;
    }
    // 75-D4 (6): an absolute threshold stays strictly below the window.
    if (policy.threshold_tokens >= policy.context_window_tokens) {
        category_logger(LogCategory::Agent)
            .warn("compaction threshold_tokens (" + std::to_string(policy.threshold_tokens) +
                  ") clamped below context_window_tokens (" +
                  std::to_string(policy.context_window_tokens) + ")");
        policy.threshold_tokens = policy.context_window_tokens - 1;
    }
    // 75-D4 (7) / 75-D5: materialize the ratio trigger and clamp it into
    // [kMinEffectiveThresholdTokens, window - 1] by construction, so the wired
    // policy's effective threshold cannot be 0 or reach the window.
    if (policy.threshold_tokens == 0) {
        const std::size_t span = policy.context_window_tokens - policy.reserve_output_tokens;
        const std::size_t candidate =
            static_cast<std::size_t>(policy.threshold_ratio * static_cast<double>(span));
        const std::size_t bounded =
            std::min(std::max(candidate, kMinEffectiveThresholdTokens),
                     policy.context_window_tokens - 1);
        if (bounded != candidate) {
            category_logger(LogCategory::Agent)
                .warn("compaction threshold_ratio produced " + std::to_string(candidate) +
                      "; clamped to " + std::to_string(bounded));
        }
        policy.threshold_tokens = bounded;
    }
    policy.enabled = settings.enabled || policy.threshold_tokens > 0 ||
                     policy.context_window_tokens > 0;

    // 75-D5: construction-guaranteed defensive check; unreachable if the
    // normalization above is correct.
    if (policy.context_window_tokens > 0 && !policy.context_budget_consistent()) {
        throw ConfigError("internal: compaction budget policy is inconsistent");
    }
    return policy;
}

HandoffPolicy to_handoff_policy(const Config& config) {
    const HandoffSettings& settings = config.handoff;
    HandoffPolicy          policy;
    policy.enabled            = settings.enabled;
    policy.summarizer_model   = settings.summarizer_model;
    policy.max_summary_tokens = settings.max_summary_tokens;
    policy.max_summary_bytes  = settings.max_summary_bytes;
    policy.max_input_bytes    = settings.max_input_bytes;
    policy.keep_recent_turns  = settings.keep_recent_turns;

    if (policy.max_summary_bytes > PersistenceConfig{}.max_payload_bytes) {
        throw ConfigError(
            "[handoff].max_summary_bytes must be <= PersistenceConfig::max_payload_bytes");
    }
    return policy;
}

std::optional<std::string> clamp_or_refuse_root(const std::filesystem::path& canonical_root,
                                                const std::filesystem::path& home) {
    std::error_code error;
    std::filesystem::path root = std::filesystem::weakly_canonical(canonical_root, error);
    if (error) {
        root = canonical_root.lexically_normal();
    }

    if (!home.empty()) {
        std::error_code home_error;
        std::filesystem::path canonical_home = std::filesystem::weakly_canonical(home, home_error);
        if (home_error) {
            canonical_home = home.lexically_normal();
        }
        if (canonical_home != root && path_is_within(canonical_home, root)) {
            return "workspace root contains $HOME: " + root.string();
        }
    }

    static const std::filesystem::path kSensitive[] = {
        "/",     "/home", "/etc",  "/usr", "/bin", "/sbin",
        "/lib",  "/lib64", "/var", "/boot", "/root", "/opt",
    };
    for (const std::filesystem::path& sensitive : kSensitive) {
        if (path_is_within(sensitive, root)) {
            return "workspace root is a sensitive system path: " + root.string();
        }
    }
    return std::nullopt;
}

std::optional<std::string> resolve_session_directory(std::string_view             raw,
                                                     const std::filesystem::path& active_root,
                                                     const std::filesystem::path& home,
                                                     std::filesystem::path&       out) {
    std::string text = trim_copy(raw);
    if (text.size() >= 2 &&
        ((text.front() == '"' && text.back() == '"') ||
         (text.front() == '\'' && text.back() == '\''))) {
        text = trim_copy(std::string_view{text}.substr(1, text.size() - 2));
    }

    std::filesystem::path candidate;
    if (text.empty() || text == ".") {
        candidate = active_root;
    } else if (text == "~") {
        if (home.empty()) {
            return "cannot expand `~`: $HOME is not set";
        }
        candidate = home;
    } else if (text.size() >= 2 && text[0] == '~' && text[1] == '/') {
        if (home.empty()) {
            return "cannot expand `~`: $HOME is not set";
        }
        candidate = home / text.substr(2);
    } else if (text.front() == '~') {
        return "cannot expand `" + text + "`: use `~` or `~/...`";
    } else {
        candidate = std::filesystem::path{text};
        if (candidate.is_relative()) {
            candidate = active_root / candidate;
        }
    }

    std::error_code       error;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(candidate, error);
    if (error || canonical.empty()) {
        return "cannot resolve directory: " + candidate.string();
    }
    canonical = canonical.lexically_normal();
    if (!std::filesystem::is_directory(canonical, error) || error) {
        return "not a directory: " + canonical.string();
    }
    if (std::optional<std::string> refusal = clamp_or_refuse_root(canonical, home)) {
        return refusal;
    }
    out = std::move(canonical);
    return std::nullopt;
}

} // namespace ymh
