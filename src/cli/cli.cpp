#include "ymh/cli/cli.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include "ymh/agent/message.hpp"
#include "ymh/agent/prompt_images.hpp"
#include "ymh/cli/assistant_stream_printer.hpp"
#include "ymh/cli/headless.hpp"
#include "ymh/cli/provider_factory.hpp"
#include "ymh/cli/session_cli.hpp"
#include "ymh/cli/stream_receiver.hpp"
#include "ymh/cli/wiring.hpp"
#include "ymh/host/host_launcher.hpp"
#include "ymh/host/runtime_paths.hpp"
#include "ymh/host/workspace_host.hpp"
#include "ymh/registry/doctor_cli.hpp"
#include "ymh/registry/workspace_cli.hpp"
#include "ymh/config/config.hpp"
#include "ymh/llm/model_profile.hpp"
#include "ymh/llm/redaction.hpp"
#include "ymh/core/event.hpp"
#include "ymh/core/fs.hpp"
#include "ymh/core/logging.hpp"
#include "ymh/core/tty.hpp"
#include "ymh/core/version.hpp"
#include "ymh/execution/confinement.hpp"
#include "ymh/execution/config.hpp"
#include "ymh/llm/provider_registry.hpp"
#include "ymh/mcp/mcp_manager.hpp"
#include "ymh/mcp/mcp_oauth.hpp"
#include "ymh/mcp/mcp_types.hpp"
#include "ymh/registry/liveness.hpp"
#include "ymh/registry/registry.hpp"
#include "ymh/session/events.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/transport/host_connection.hpp"
#include "ymh/ui/session_catalog.hpp"
#include "ymh/ui/supervisor.hpp"
#include "ymh/ui/supervisor_presence.hpp"

namespace ymh {

namespace {

StreamDisposition handle_session_event(const Event& event, std::ostream& out, std::ostream& err,
                                       AssistantStreamPrinter* printer, bool live) {
    AssistantStreamPrinter  local;
    AssistantStreamPrinter& sink = printer != nullptr ? *printer : local;
    if (sink.feed(event, out, err, false).handled) {
        return StreamDisposition::Continue;
    }
    if (event.type == EventType::Notification) {
        try {
            const auto note = event.payload.get<payload::Notification>();
            if (!note.message.empty()) {
                out << "\nnotify: " << note.message << "\n";
                out.flush();
                if (live) {
                    (void)write_bell(STDOUT_FILENO);
                }
            }
        } catch (const std::exception&) {
        }
        return StreamDisposition::Continue;
    }
    if (event.type == EventType::TurnFailed) {
        err << "ymh: turn failed\n";
        return StreamDisposition::TurnFailed;
    }
    if (event.type == EventType::TurnEnded || event.type == EventType::TurnCancelled) {
        out << '\n';
        return StreamDisposition::TurnFinished;
    }
    return StreamDisposition::Continue;
}

} // namespace

StreamDisposition handle_stream_notification(const protocol::StreamNotification& stream,
                                             std::ostream& out, std::ostream& err,
                                             AssistantStreamPrinter* printer) {
    if (stream.envelope.event_skipped) {
        return StreamDisposition::Skipped;
    }
    return handle_session_event(stream.envelope.event, out, err, printer, !stream.replay);
}

StreamDisposition handle_live_notification(const protocol::LiveNotification& live,
                                           std::ostream& out, std::ostream& err,
                                           AssistantStreamPrinter* printer) {
    if (live.envelope.event_skipped) {
        return StreamDisposition::Skipped;
    }
    return handle_session_event(live.envelope.event, out, err, printer, true);
}

namespace {

void add_common(CLI::App& app, CliInvocation& invocation) {
    app.add_flag("-V,--version", invocation.version_requested, "Print version and exit");
    app.add_option("--resume", invocation.session, "Resume session ID");
    app.add_flag("--new", invocation.new_session, "Force a new session");
    app.add_option("--root", invocation.workspace, "Project root (default: cwd)");
    app.add_option("--config", invocation.config_path, "Global config file override");
    app.add_option("--model", invocation.model, "Override the model");
    app.add_option("--endpoint", invocation.endpoint, "Select a named endpoint (literal-id path)");
    app.add_option("--provider", invocation.provider, "Override the provider");
    app.add_option("--base-url", invocation.base_url, "Override the LLM base URL");
    app.add_option("--api-key-env", invocation.api_key_env, "Override the API-key env var name");
    app.add_option("--log-level", invocation.log_level, "Override the log level");
    app.add_option("--reasoning-effort", invocation.reasoning_effort,
                   "Override the reasoning effort");
    app.add_flag("-v,--verbose", invocation.verbose, "Verbose diagnostics");
}

Config load_invocation_config(const CliInvocation& invocation,
                              const std::filesystem::path& root) {
    ConfigPaths paths;
    paths.global = invocation.config_path.empty()
                       ? default_global_config_path()
                       : std::filesystem::path{invocation.config_path};
    paths.workspace = workspace_config_path(root);
    Config config   = load_config(paths);

    if (!invocation.model.empty()) {
        config.agent.model = invocation.model;
    }
    if (!invocation.endpoint.empty()) {
        config.llm.active_endpoint = invocation.endpoint;
    }
    if (!invocation.provider.empty()) {
        config.llm.provider = invocation.provider;
    }
    if (!invocation.base_url.empty()) {
        config.llm.base_url = invocation.base_url;
    }
    if (!invocation.api_key_env.empty()) {
        config.llm.api_key_env = invocation.api_key_env;
    }
    if (!invocation.log_level.empty()) {
        config.logging.level = invocation.log_level;
    }
    if (!invocation.reasoning_effort.empty()) {
        config.agent.reasoning_effort = invocation.reasoning_effort;
    }
    validate_llm_references(config);
    return config;
}

std::filesystem::path resolve_workspace(const CliInvocation& invocation) {
    if (!invocation.workspace.empty()) {
        return std::filesystem::path{invocation.workspace};
    }
    return std::filesystem::current_path();
}

std::filesystem::path effective_global_config(const CliInvocation& invocation) {
    if (!invocation.config_path.empty()) {
        return std::filesystem::path{invocation.config_path};
    }
    return default_global_config_path();
}

// 21-D17: the commands that scaffold and load config, and get config-derived
// logging. `Daemon`/`Session`/`Doctor`/`Config`/`Version` run on defaults.
bool command_loads_config(CliInvocation::Command command) {
    switch (command) {
        case CliInvocation::Command::Tui:
        case CliInvocation::Command::Run:
        case CliInvocation::Command::List:
        case CliInvocation::Command::Show:
        case CliInvocation::Command::Replay:
        case CliInvocation::Command::Fork:
        case CliInvocation::Command::Mcp:
            return true;
        case CliInvocation::Command::Daemon:
        case CliInvocation::Command::Session:
        case CliInvocation::Command::Doctor:
        case CliInvocation::Command::Config:
        case CliInvocation::Command::Version:
            return false;
    }
    return false;
}

void scaffold_for_invocation(const CliInvocation& invocation,
                             const std::filesystem::path& root) {
    if (!command_loads_config(invocation.command)) {
        return;
    }
    // 21-D13: scaffold only the conventional location; an explicit `--config`
    // is never created (the empty target hits scaffold_config's skip branch).
    const std::filesystem::path target =
        invocation.config_path.empty() ? default_global_config_path() : std::filesystem::path{};
    (void)scaffold_config(root, target, &category_logger(LogCategory::Filesystem));
}

std::string_view verdict_name(PolicyVerdict verdict) {
    switch (verdict) {
        case PolicyVerdict::Allow: return "allow";
        case PolicyVerdict::Ask:   return "ask";
        case PolicyVerdict::Deny:  return "deny";
    }
    return "?";
}

std::string iso8601_utc(std::chrono::system_clock::time_point point) {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(point);
    std::tm           utc{};
    gmtime_r(&seconds, &utc);
    char buffer[32];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
        return "?";
    }
    return buffer;
}

std::string file_mtime_iso8601(const std::filesystem::path& path, std::error_code& error) {
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error) {
        return {};
    }
    return iso8601_utc(std::chrono::clock_cast<std::chrono::system_clock>(modified));
}

int run_config_command(const CliInvocation& invocation, std::ostream& out, std::ostream& err) {
    if (invocation.config_args.size() != 1 || invocation.config_args[0] != "path") {
        err << "ymh: usage: ymh config path\n";
        return 2;
    }
    const std::filesystem::path path = effective_global_config(invocation);
    std::error_code             error;
    const bool                  exists = std::filesystem::exists(path, error) && !error;
    out << path.string() << (exists ? " (exists)" : " (missing)") << '\n';
    if (exists) {
        error.clear();
        const std::string modified = file_mtime_iso8601(path, error);
        const auto        size     = std::filesystem::file_size(path, error);
        if (!error) {
            out << "  modified: " << modified << "  size: " << size << " bytes\n";
        }
    }

    const std::filesystem::path workspace_path = workspace_config_path(resolve_workspace(invocation));
    error.clear();
    const bool workspace_exists = std::filesystem::exists(workspace_path, error) && !error;
    out << "  workspace: " << workspace_path.string()
        << (workspace_exists ? " (exists)" : " (missing)") << '\n';

    ConfigPaths paths;
    paths.global    = path;
    paths.workspace = workspace_path;
    try {
        const Config           config = load_config(paths);
        const PermissionConfig policy = to_permission_config(config);
        const auto             effect_of = [&policy](std::string_view id) {
            for (const PolicyRule& rule : policy.rules) {
                if (rule.id == id) {
                    return verdict_name(rule.effect);
                }
            }
            return std::string_view{"?"};
        };
        out << "  effective: default=" << verdict_name(policy.default_verdict)
            << " read=" << effect_of("default.read_file")
            << " write=" << effect_of("default.write_file")
            << " shell=" << effect_of("default.shell")
            << " rules=" << config.permissions.rules.size()
            << " mcp_servers=" << config.mcp.servers.size()
            << " ask_timeout="
            << (policy.permission_timeout.count() == 0
                    ? std::string{"none"}
                    : std::to_string(policy.permission_timeout.count() / 1000) + "s")
            << '\n';
        // 116-D1: the sandbox setting and whether L2 kernel confinement is
        // actually active decide what a `default: allow` deployment still
        // cannot touch; surface both next to the policy summary.
        const SandboxMode sandbox = effective_sandbox_mode(config);
        // 119-D1/D38: report the parsed baseline (canonical mode names), the
        // effective ceiling, and the approval policy; deprecation notes go to
        // stderr so the machine-readable summary stays on stdout.
        const std::string& max_mode =
            config.sandbox.max_mode.empty() ? config.sandbox.mode : config.sandbox.max_mode;
        std::string backend = std::string{default_sandbox_provider().backend()};
        if (sandbox == SandboxMode::DangerFullAccess) {
            backend += " (bypassed)";
        } else if (const auto enforcement = default_sandbox_provider().enforcement(sandbox);
                   enforcement.has_value()) {
            backend += *enforcement == SandboxEnforcement::Full ? " (full)" : " (partial)";
        } else {
            backend += " (unavailable)";
        }
        out << "  sandbox: " << config.sandbox.mode
            << "  approval: " << config.approval.policy
            << "  max_mode: " << max_mode
            << "  backend: " << backend
            << "  network: unconfined" << '\n';
        for (const std::string& warning : config.warnings) {
            err << "note: " << warning << '\n';
        }
    } catch (const std::exception& load_error) {
        out << "  effective: (not loaded)\n";
        err << "ymh: config error: " << load_error.what() << '\n';
        return 1;
    }
    out << "  note: this file is read once, when a workspace daemon starts;\n"
           "        after editing it run `ymh daemon stop <path>` (the next start\n"
           "        re-reads it) — a running daemon keeps the old policy.\n";
    return 0;
}

int run_mcp_command(const CliInvocation& invocation, const Config& config,
                    std::ostream& out, std::ostream& err) {
    if (invocation.mcp_server.empty() ||
        (invocation.mcp_action != "login" && invocation.mcp_action != "logout")) {
        err << "ymh: usage: ymh mcp login <server> [--no-browser] | ymh mcp logout <server>\n";
        return 2;
    }
    if (invocation.mcp_action == "logout") {
        std::string error;
        if (!mcp_oauth_logout(invocation.mcp_server, &error)) {
            err << "ymh: " << error << '\n';
            return 1;
        }
        out << "ymh: cleared OAuth credentials for MCP server '" << invocation.mcp_server
            << "'\n";
        return 0;
    }

    McpConfig mcp_config;
    try {
        mcp_config = to_mcp_config(config);
    } catch (const ConfigError& error) {
        err << "ymh: " << error.what() << '\n';
        return 2;
    }
    const std::string wanted = normalize_mcp_server_id(invocation.mcp_server);
    const McpServerConfig* found = nullptr;
    for (const McpServerConfig& server : mcp_config.servers) {
        if (server.id.value == invocation.mcp_server || server.id.value == wanted) {
            found = &server;
            break;
        }
    }
    if (found == nullptr) {
        err << "ymh: unknown MCP server '" << invocation.mcp_server << "'\n";
        return 2;
    }
    if (found->transport != McpTransportKind::HttpSse) {
        err << "ymh: MCP server '" << found->id.value << "' is not an HTTP server\n";
        return 2;
    }
    for (const std::string& header : found->header_env) {
        const std::size_t equals = header.find('=');
        const std::string name =
            equals == std::string::npos ? header : header.substr(0, equals);
        std::string lowered;
        lowered.reserve(name.size());
        for (const char c : name) {
            lowered.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(c))));
        }
        if (lowered == "authorization") {
            err << "ymh: MCP server '" << found->id.value
                << "' has an explicit Authorization header; remove it to use OAuth login\n";
            return 2;
        }
    }
    if (found->url.empty()) {
        err << "ymh: MCP server '" << found->id.value << "' has no url\n";
        return 2;
    }

    McpOAuthLoginOptions options;
    options.server_id = found->id.value;
    options.server_url = found->url;
    options.oauth = found->oauth;
    options.no_browser = invocation.mcp_no_browser;
    options.in = &std::cin;
    options.out = &out;
    options.err = &err;
    try {
        (void)mcp_oauth_login(options);
    } catch (const McpError& error) {
        err << "ymh: " << error.what() << '\n';
        return 1;
    } catch (const std::exception& error) {
        err << "ymh: OAuth login failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

// CLI11 reports `--help`/`--help-all` by throwing a `ParseError` whose `what()`
// is a fixed internal message; the actual help text must be requested from the
// app. Prefer the help of the subcommand that was parsed (e.g. `ymh run --help`),
// falling back to the top-level help.
std::string help_text(CLI::App& app, std::initializer_list<CLI::App*> subcommands) {
    for (CLI::App* subcommand : subcommands) {
        if (subcommand != nullptr && subcommand->parsed()) {
            return subcommand->help();
        }
    }
    return app.help();
}

std::string host_usage() {
    return "ymh --host --workspace <uuid> --root <canonical-root> --socket <path>\n"
           "          [--config <path>] [--config-digest <hex>] [--boot-id <uuid>]\n"
           "          [--predecessor-boot-id <uuid>]\n";
}

bool contains_host_flag(const std::vector<std::string>& args) {
    return std::find(args.begin(), args.end(), "--host") != args.end();
}

int run_host_command(const std::vector<std::string>& args, std::ostream& out, std::ostream& err) {
    std::string workspace_id;
    std::string root;
    std::string socket_path;
    std::string config_path;
    std::string config_digest;
    std::string boot_id;
    std::string predecessor_boot_id;

    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string& argument = args[index];
        if (argument == "--host") {
            continue;
        }
        if (argument == "--help" || argument == "-h") {
            out << host_usage();
            return 0;
        }
        auto take_value = [&](std::string& target) {
            if (index + 1 >= args.size()) {
                return false;
            }
            target = args[++index];
            return true;
        };
        if (argument == "--workspace") {
            if (!take_value(workspace_id)) { err << host_usage(); return 2; }
        } else if (argument == "--root") {
            if (!take_value(root)) { err << host_usage(); return 2; }
        } else if (argument == "--socket") {
            if (!take_value(socket_path)) { err << host_usage(); return 2; }
        } else if (argument == "--config") {
            if (!take_value(config_path)) { err << host_usage(); return 2; }
        } else if (argument == "--config-digest") {
            if (!take_value(config_digest)) { err << host_usage(); return 2; }
        } else if (argument == "--boot-id") {
            if (!take_value(boot_id)) { err << host_usage(); return 2; }
        } else if (argument == "--predecessor-boot-id") {
            if (!take_value(predecessor_boot_id)) { err << host_usage(); return 2; }
        } else {
            err << "ymh --host: unknown argument '" << argument << "'\n";
            return 2;
        }
    }

    if (workspace_id.empty() || root.empty()) {
        err << host_usage();
        return 2;
    }

    std::error_code error;
    if (!std::filesystem::is_directory(root, error)) {
        err << "ymh --host: workspace root is not a directory: " << root << '\n';
        return static_cast<int>(HostExitCode::WorkspaceMissing);
    }
    const std::filesystem::path canonical = std::filesystem::canonical(root, error);
    if (error) {
        err << "ymh --host: cannot canonicalize " << root << '\n';
        return static_cast<int>(HostExitCode::WorkspaceMissing);
    }

    Config config;
    try {
        ConfigPaths paths;
        paths.global = config_path.empty() ? default_global_config_path()
                                           : std::filesystem::path{config_path};
        paths.workspace = workspace_config_path(canonical);
        config = load_config(paths);
    } catch (const ConfigError& config_error) {
        err << "ymh --host: " << config_error.what() << '\n';
        return 2;
    }

    // 89-D16: a workspace root that is a strict ancestor of $HOME (or a
    // sensitive system path) would let the L2 write grant bless the whole home
    // tree -- refuse before any daemon turn runs. `$HOME` itself is allowed:
    // its `.ymh` is the global store and the user chose that root explicitly.
    {
        const char*                    home_env = std::getenv("HOME");
        const std::filesystem::path    home =
            home_env != nullptr ? std::filesystem::path{home_env} : std::filesystem::path{};
        if (const std::optional<std::string> refusal = clamp_or_refuse_root(canonical, home)) {
            err << "ymh --host: " << *refusal << '\n';
            return 2;
        }
    }

    HostConfig host_config;
    host_config.workspace      = WorkspaceId{workspace_id};
    host_config.workspace_root = canonical;
    try {
        host_config.socket_path = socket_path.empty()
                                      ? local_host_socket_path(workspace_id)
                                      : std::filesystem::path{socket_path};
    } catch (const std::exception& socket_error) {
        err << "ymh --host: cannot resolve socket path: " << socket_error.what() << '\n';
        return 2;
    }
    host_config.log_sink       = workspace_log_path(canonical);
    host_config.registry       = default_registry_config();
    host_config.persistence.db_path   = canonical / ".ymh" / "sessions.db";
    host_config.persistence.lock_path = workspace_lock_path(canonical);
    host_config.config                = std::move(config);
    host_config.config_digest         = config_digest;
    {
        // Resolve before `run()` chdirs into the workspace: the turn-boundary
        // permission refresh re-reads this file from the daemon.
        const std::filesystem::path global =
            config_path.empty() ? default_global_config_path()
                                : std::filesystem::path{config_path};
        std::error_code           path_error;
        const std::filesystem::path absolute = std::filesystem::weakly_canonical(global, path_error);
        host_config.config_path = path_error ? global : absolute;
    }
    host_config.provider_factory      = make_provider_factory({});
    host_config.foreground            = false;
    host_config.require_owner         = true;
    host_config.watchdog_disabled     = false;
    if (!boot_id.empty()) {
        host_config.boot_id = HostBootId{boot_id};
    }
    if (!predecessor_boot_id.empty()) {
        host_config.predecessor_boot_id = HostBootId{predecessor_boot_id};
    }

    std::unique_ptr<WorkspaceHost> host;
    try {
        host = WorkspaceHost::create(std::move(host_config));
    } catch (const HostError& host_error) {
        err << "ymh --host: " << host_error.what() << '\n';
        return static_cast<int>(HostExitCode::WorkspaceMissing);
    }
    return static_cast<int>(host->run());
}

constexpr std::chrono::milliseconds kOwnershipQueryTimeout{2'000};

int report_target_error(const WorkspaceTargetResolution& resolution,
                        const std::string&                 target, std::ostream& err) {
    if (!resolution.ambiguous.empty()) {
        err << "ymh: " << resolution.ambiguous.size() << " projects start with '" << target
            << "':\n";
        for (const WorkspaceRecord& candidate : resolution.ambiguous) {
            err << "  " << candidate.id.value << '\t' << candidate.canonicalPath.string() << '\t'
                << candidate.displayTitle << '\n';
        }
        err << "ymh: provide more characters to identify one project\n";
        return 2;
    }
    err << "ymh: unknown project: " << target << '\n';
    return 2;
}

int run_daemon_stop(const std::vector<std::string>& args, bool force, bool cancel_turns,
                    std::ostream& out, std::ostream& err) {
    if (args.size() > 2) {
        err << "ymh: usage: ymh daemon stop [<project-path|title|id>] "
               "[--force] [--cancel-turns]\n";
        return 2;
    }

    std::string target;
    if (args.size() == 2) {
        target = args[1];
    }
    if (target.empty()) {
        std::error_code error;
        const std::filesystem::path cwd = std::filesystem::current_path(error);
        if (error) {
            err << "ymh: cannot resolve the current directory: " << error.message() << '\n';
            return 2;
        }
        target = cwd.string();
    }

    std::unique_ptr<WorkspaceRegistry> registry;
    try {
        registry = WorkspaceRegistry::open(default_registry_config());
    } catch (const std::exception& registry_error) {
        err << "ymh: registry unavailable: " << registry_error.what() << '\n';
        return 1;
    }

    WorkspaceTargetResolution resolution = resolve_workspace_target(*registry, target);
    if (!resolution.resolved.has_value() || !resolution.ambiguous.empty()) {
        return report_target_error(resolution, target, err);
    }
    const WorkspaceRecord record = std::move(*resolution.resolved);

    const HostLiveness liveness = registry->probeLiveness(record.id);
    if (liveness == HostLiveness::Absent) {
        out << "not running " << record.id.value << '\n';
        return 0;
    }
    if (liveness == HostLiveness::Remote) {
        err << "ymh: project " << record.id.value
            << " is running on another host; stop it there\n";
        return 1;
    }
    if (liveness == HostLiveness::Stale) {
        // Stop owns the whole lifecycle: a claim whose lock is free is cleared
        // here. There is no separate `reap` step to point at.
        const bool cleared = registry->reapHost(record.id);
        out << (cleared ? "cleared stale claim " : "cleared claim ") << record.id.value << '\n';
        return 0;
    }

    try {
        protocol::HostConnection connection;
        connection.connect(record.host->socketPath.string());
        const protocol::HelloResult hello =
            connection.handshake(protocol::ServerProfile::Interactive,
                                 protocol::ClientInstanceId{generate_uuid_v4()},
                                 protocol::ClientRole::Observer);
        const protocol::OwnershipView view =
            connection
                .request(protocol::method::kHostOwnership, nlohmann::json::object(),
                         kOwnershipQueryTimeout)
                .get<protocol::OwnershipView>();
        const bool interactive = ::isatty(STDIN_FILENO) != 0;
        if (!daemon_stop_may_proceed(view.live_supervisors, view.live_automation,
                                     hello.active_turns, force, cancel_turns, interactive,
                                     std::cin, out, err, record.id.value)) {
            connection.close();
            return 1;
        }
        [[maybe_unused]] const nlohmann::json reply = connection.request(
            protocol::method::kHostShutdown,
            {{"reason", "daemon_stop"}, {"force", force && cancel_turns}});
        connection.close();
    } catch (const protocol::RpcException& stop_error) {
        // The daemon answered and deliberately refused (live owners or a turn
        // that started after our hello). Never escalate a refusal into a
        // signal: that is exactly the path that silently cancelled a turn.
        err << "ymh: cannot stop daemon: " << stop_error.what() << '\n';
        if (stop_error.code() == protocol::code_value(protocol::AppCode::TurnsInFlight)) {
            err << "ymh: pass --force --cancel-turns to stop it anyway (this cancels "
                   "the in-flight turn(s))\n";
        } else {
            err << "ymh: inspect ownership with: ymh doctor --root " << record.id.value
                << '\n';
        }
        return 1;
    } catch (const std::exception& stop_error) {
        if (!force) {
            err << "ymh: cannot stop daemon: " << stop_error.what() << '\n'
                << "ymh: inspect ownership with: ymh doctor --root " << record.id.value
                << '\n';
            return 1;
        }
        // `--force` is the last resort for a wedged daemon whose socket no
        // longer answers. Signal only a lock holder that is provably this
        // workspace's daemon (same boot nonce) and alive in this PID namespace.
        const WorkspaceLockProbe lock = probeWorkspaceLock(record.canonicalPath, false);
        const bool ours = lock.held && lock.pid.has_value() &&
                          lock.bootId.has_value() &&
                          *lock.bootId == record.host->bootId.value;
        if (!ours || killHint(*lock.pid) != KillHint::Alive) {
            err << "ymh: cannot stop daemon: " << stop_error.what() << '\n'
                << "ymh: inspect ownership with: ymh doctor --root " << record.id.value
                << '\n';
            return 1;
        }
        (void)::kill(*lock.pid, SIGTERM);
        const auto term_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (std::chrono::steady_clock::now() < term_deadline &&
               registry->probeLiveness(record.id) == HostLiveness::Live) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        if (registry->probeLiveness(record.id) == HostLiveness::Live &&
            killHint(*lock.pid) == KillHint::Alive) {
            (void)::kill(*lock.pid, SIGKILL);
        }
    }

    // The daemon drains before it releases the sidecar lock. Wait briefly so
    // the next start cannot race the old generation; clear a leftover claim
    // only once the lock is free.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
    while (std::chrono::steady_clock::now() < deadline) {
        if (registry->probeLiveness(record.id) != HostLiveness::Live) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    if (registry->probeLiveness(record.id) == HostLiveness::Stale) {
        (void)registry->reapHost(record.id);
    }
    out << "stopped " << record.id.value << '\n';
    return 0;
}

std::optional<std::filesystem::path> canonicalize(const std::filesystem::path& root) {
    std::error_code error;
    const std::filesystem::path canonical = std::filesystem::canonical(root, error);
    if (error) {
        return std::nullopt;
    }
    return canonical;
}

// Registers the workspace if it is absent; returns the row. Never spawns.
std::optional<WorkspaceRecord> find_or_register_workspace(
    const std::filesystem::path& canonical, std::ostream& err) {
    try {
        std::unique_ptr<WorkspaceRegistry> reader =
            WorkspaceRegistry::openReadOnly(default_registry_config());
        if (const std::optional<WorkspaceRecord> row = reader->findByCanonicalPath(canonical)) {
            return row;
        }
    } catch (const std::exception&) {
    }
    try {
        std::unique_ptr<WorkspaceRegistry> writer =
            WorkspaceRegistry::open(default_registry_config());
        if (const std::optional<WorkspaceRecord> row = writer->findByCanonicalPath(canonical)) {
            return row;
        }
        return writer->registerWorkspace(canonical, canonical.filename().string());
    } catch (const std::exception& error) {
        err << "ymh: cannot register project: " << error.what() << '\n';
        return std::nullopt;
    }
}

// 22 §6.2/§6.4 (S4): the CLI-side synchronous twin of the catalog reader. It
// reads each registered workspace's `sessions.db` through the shared
// `read_workspace_history` helper and returns the workspace storing `session`.
// An unknown id is `nullopt`; a duplicate resolves to the newest `updatedAt`
// (tie-break canonical path) with a stderr warning.
std::optional<WorkspaceRecord> resolve_session_workspace(WorkspaceRegistry& registry,
                                                         const std::string& session,
                                                         std::ostream& err) {
    if (session.empty()) {
        return std::nullopt;
    }
    std::optional<WorkspaceRecord> best;
    std::int64_t                   best_updated = std::numeric_limits<std::int64_t>::min();
    std::size_t                    matches = 0;
    for (const WorkspaceRecord& record : registry.listWorkspaces()) {
        const bool live = registry.probeLiveness(record.id) == HostLiveness::Live;
        const ui::WorkspaceHistory history = ui::read_workspace_history(record, live);
        if (history.note.has_value()) {
            continue;
        }
        for (const ui::SessionHistoryEntry& entry : history.sessions) {
            if (entry.id.value != session) {
                continue;
            }
            ++matches;
            const bool newer = !best.has_value() || entry.updatedAt > best_updated;
            const bool tie = best.has_value() && entry.updatedAt == best_updated &&
                             record.canonicalPath.string() < best->canonicalPath.string();
            if (newer || tie) {
                best         = record;
                best_updated = entry.updatedAt;
            }
            break;
        }
    }
    if (matches > 1) {
        err << "ymh: warning: session " << session << " found in " << matches
            << " workspaces; using " << best->canonicalPath.string() << '\n';
    }
    return best;
}

int run_supervisor_entry(const std::filesystem::path& root, const Config& config,
                         const std::filesystem::path& config_path, bool verbose,
                         const std::string& resume_session, bool new_session,
                         std::ostream& err) {
    // 22 §6.1 (S4, decision 22-D5): a `--resume` id resolves the session's own
    // workspace, which overrides the cwd/`--workspace` root for the supervisor's
    // initial workspace and daemon target. The config already loaded for the
    // original root is unchanged.
    std::filesystem::path        resolved_root = root;
    std::optional<SessionId>     resume_id;
    if (!resume_session.empty()) {
        std::unique_ptr<WorkspaceRegistry> reader;
        try {
            reader = WorkspaceRegistry::openReadOnly(default_registry_config());
        } catch (const std::exception& error) {
            err << "ymh: registry unavailable: " << error.what() << '\n';
            return 1;
        }
        const std::optional<WorkspaceRecord> resolved =
            resolve_session_workspace(*reader, resume_session, err);
        if (!resolved.has_value()) {
            err << "ymh: unknown session: " << resume_session << '\n';
            return 1;
        }
        resolved_root = resolved->canonicalPath;
        resume_id     = SessionId{resume_session};
    }

    const std::optional<std::filesystem::path> canonical = canonicalize(resolved_root);
    if (!canonical.has_value()) {
        err << "ymh: cannot canonicalize " << resolved_root << '\n';
        return 1;
    }
    // 53-D1/53-A1/53-A5: a bare `ymh` eagerly registers the cwd workspace row
    // and spawns/attaches its daemon before the loop (reverting 49-D1). The
    // registry/canonicalize failure stays fatal; the spawn failure degrades only
    // for the bare case (53-F1).
    const bool                     explicit_activation = !resume_session.empty() || new_session;
    std::optional<WorkspaceRecord> row = find_or_register_workspace(*canonical, err);
    if (!row.has_value()) {
        return 1;
    }

    std::unique_ptr<WorkspaceRegistry> registry;
    try {
        registry = WorkspaceRegistry::open(default_registry_config());
    } catch (const std::exception& error) {
        err << "ymh: registry unavailable: " << error.what() << '\n';
        return 1;
    }

    ForkExecLauncher launcher;
    HostLifecycle    lifecycle(launcher, *registry, config_path);

    // 87-D2/87-A2: the bare-`ymh` `ensureRunning` is a transient liveness probe
    // (its returned connection is discarded via RAII), so it uses a fresh
    // non-owning identity. The durable TUI link keeps the process-wide identity
    // (`process_client_instance()`), which `options.identity` below pins.
    const AttachIdentity identity{ui::process_client_instance(),
                                  protocol::ClientRole::Supervisor};
    std::optional<std::string> startup_notice;
    bool                       attached_existing = false;
    bool                       ensured           = false;
    try {
        const AttachResult attach =
            lifecycle.ensureRunning(row->id, ui::probe_attach_identity(), AttachBudget{});
        attached_existing = !attach.spawned;
        if (!attach.notice.empty()) {
            startup_notice = attach.notice;
        }
        ensured           = true;
    } catch (const std::exception& error) {
        // 53-D1 step 4: an explicit activation (`--resume`/`--new`) stays fatal;
        // a bare `ymh` records the failure and continues unmodeled (53-F1).
        if (explicit_activation) {
            err << "ymh: cannot attach to workspace daemon: " << error.what() << '\n';
            return 1;
        }
        startup_notice = "cannot start workspace daemon: " + std::string{error.what()};
    }

    ui::DaemonSetScanner scanner(*registry, std::chrono::milliseconds{2'000}, {});
    std::vector<ui::SupervisorWorkspace> attached = scanner.scanOnce();
    if (ensured && attached.empty()) {
        const std::optional<WorkspaceRecord> refreshed = registry->findById(row->id);
        if (refreshed.has_value() && refreshed->host.has_value()) {
            ui::SupervisorWorkspace workspace;
            workspace.id = ui::WorkspaceId{refreshed->id.value};
            workspace.cwd = refreshed->canonicalPath.string();
            workspace.title = refreshed->displayTitle;
            workspace.socket_path = refreshed->host->socketPath.string();
            workspace.boot_id = refreshed->host->bootId.value;
            attached.push_back(std::move(workspace));
        }
    }

    // The daemon re-reads the permission section at every turn boundary (and
    // when a client with a different config digest attaches), so a permissions
    // edit no longer needs a restart. Everything else in the config (model,
    // MCP, sandbox) is still frozen at daemon start.
    if (attached_existing) {
        const std::string note =
            "config: attached to a running daemon; permission edits apply from the next turn, "
            "other edits need `ymh daemon stop <path>`";
        if (startup_notice.has_value()) {
            *startup_notice += "  ·  " + note;
        } else {
            startup_notice = note;
        }
    }

    ui::SupervisorRunOptions options;
    options.workspaces = std::move(attached);
    options.initial_workspace = *canonical;
    options.config = config;
    options.verbose = verbose;
    options.force_new_session = new_session;
    options.version = YMH_VERSION;
    options.lifecycle = &lifecycle;
    options.registry = registry.get();
    options.global_config_path = config_path;
    options.identity = identity;
    options.initial_notice = std::move(startup_notice);
    if (resume_id.has_value()) {
        options.initial_resume = std::make_pair(row->id, *resume_id);
    }
    return ui::run_supervisor(options);
}

// `ymh run` against a live daemon: attach, create/resume a session, stream the turn.
int run_via_daemon(WorkspaceRegistry& registry, const WorkspaceRecord& row,
                   const std::filesystem::path& config_path, const std::string& task,
                   const std::vector<std::string>& images, const std::string& resume,
                   std::ostream& out, std::ostream& err) {
    ForkExecLauncher launcher;
    HostLifecycle    lifecycle(launcher, registry, config_path);
    AttachResult     attach;
    const AttachIdentity identity{protocol::ClientInstanceId{generate_uuid_v4()},
                                  protocol::ClientRole::Automation};
    try {
        attach = lifecycle.ensureRunning(row.id, identity);
    } catch (const std::exception& error) {
        err << "ymh: cannot attach to workspace daemon: " << error.what() << '\n';
        return 1;
    }
    if (!attach.notice.empty()) {
        err << "ymh: " << attach.notice << '\n';
    }
    protocol::HostConnection& connection = *attach.connection;
    try {
        SessionId session;
        if (!resume.empty()) {
            const nlohmann::json resumed = connection.request(
                protocol::method::kSessionResume, {{"session", resume}});
            session = SessionId{resumed.at("session").get<std::string>()};
        } else {
            const nlohmann::json created =
                connection.request(protocol::method::kSessionCreate, {{"title", "headless"}});
            session = SessionId{created.at("session").get<std::string>()};
        }

        protocol::StreamFrom beginning;
        beginning.kind = protocol::StreamFrom::Kind::Beginning;
        nlohmann::json subscribe;
        protocol::to_json(subscribe, protocol::SubscribeParams{session, beginning});
        static_cast<void>(
            connection.request(protocol::method::kEventSubscribe, std::move(subscribe)));

        // No `--image`: keep the plain string payload. With explicit images,
        // send a Message whose Image blocks the daemon can consume as-is.
        nlohmann::json message_payload = task;
        if (!images.empty()) {
            Message message;
            message.role = Role::User;
            ContentBlock text_block;
            text_block.kind = ContentBlockKind::Text;
            text_block.text = task;
            message.content.push_back(std::move(text_block));
            const PromptImageResult attached =
                attach_image_sources(message, images, row.canonicalPath);
            for (const std::string& warning : attached.warnings) {
                err << "ymh: " << warning << '\n';
            }
            message_payload = nlohmann::json(message);
        }

        static_cast<void>(connection.request(
            protocol::method::kAgentPrompt,
            {{"session", session.value}, {"message", std::move(message_payload)}}));

        AssistantStreamPrinter assistant_printer;
        while (true) {
            const std::optional<protocol::Notification> notification =
                connection.nextNotification(std::chrono::minutes{10});
            if (!notification.has_value()) {
                err << "ymh: timed out waiting for the daemon turn\n";
                return 1;
            }
            StreamDisposition disposition = StreamDisposition::Continue;
            if (notification->method == protocol::notify::kEventStream) {
                const protocol::StreamNotification stream =
                    notification->params.get<protocol::StreamNotification>();
                disposition = handle_stream_notification(stream, out, err, &assistant_printer);
            } else if (notification->method == protocol::notify::kEventLive) {
                const protocol::LiveNotification live =
                    notification->params.get<protocol::LiveNotification>();
                disposition = handle_live_notification(live, out, err, &assistant_printer);
            } else {
                continue;
            }
            if (disposition == StreamDisposition::TurnFailed) {
                return 1;
            }
            if (disposition == StreamDisposition::TurnFinished) {
                return 0;
            }
        }
    } catch (const std::exception& error) {
        err << "ymh: daemon request failed: " << error.what() << '\n';
        return 1;
    }
}

std::string trim_copy(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end   = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
        --end;
    }
    return std::string{value.substr(begin, end - begin)};
}

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool prompt_import_yes(std::istream& in, std::ostream& out) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string line;
        if (!std::getline(in, line)) {
            return false;
        }
        const std::string answer = lower_copy(trim_copy(line));
        if (answer.empty() || answer == "y" || answer == "yes") {
            return true;
        }
        if (answer == "n" || answer == "no") {
            return false;
        }
        if (attempt == 0) {
            out << "     [Y/n] ";
            out.flush();
        }
    }
    return false;
}

std::optional<nlohmann::json> read_localcode_document(const std::filesystem::path& path,
                                                      std::string& reason) {
    std::error_code      error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        reason = "unreadable";
        return std::nullopt;
    }
    if (size > kLocalcodeImportMaxBytes) {
        reason = "larger than 4 MiB";
        return std::nullopt;
    }
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        reason = "unreadable";
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) {
        reason = "unreadable";
        return std::nullopt;
    }
    const std::string text = buffer.str();
    if (text.size() > kLocalcodeImportMaxBytes) {
        reason = "larger than 4 MiB";
        return std::nullopt;
    }
    try {
        nlohmann::json parsed = nlohmann::json::parse(text);
        if (!parsed.is_object()) {
            reason = "not valid JSON";
            return std::nullopt;
        }
        return parsed;
    } catch (const nlohmann::json::exception&) {
        reason = "not valid JSON";
        return std::nullopt;
    }
}

bool validate_imported_mcp(nlohmann::json& document, const nlohmann::json& localcode,
                           const std::filesystem::path& source, std::ostream& err) {
    const auto fail_import = [&](const std::string& reason) {
        err << "ymh: imported config failed validation: " << redact_secrets(reason)
            << "; writing the default config instead\n";
        return false;
    };
    const auto servers = document.find("mcp_servers");
    if (servers == document.end() || !servers->is_object() || servers->empty()) {
        return true;
    }

    Config candidate;
    try {
        apply_mcp_servers_object(candidate.mcp, document["mcp_servers"], source);
    } catch (const ConfigError& error) {
        return fail_import(error.what());
    }
    McpConfig candidate_mcp;
    try {
        candidate_mcp = to_mcp_config(candidate);
    } catch (const ConfigError& error) {
        return fail_import(error.what());
    }

    std::vector<std::string> keys;
    keys.reserve(document["mcp_servers"].size());
    for (auto it = document["mcp_servers"].begin(); it != document["mcp_servers"].end(); ++it) {
        keys.push_back(it.key());
    }

    const nlohmann::json* original = nullptr;
    if (const auto it = localcode.find("mcp_servers"); it != localcode.end() && it->is_object()) {
        original = &(*it);
    }

    std::vector<std::string> erase_keys;
    for (std::size_t index = 0; index < keys.size(); ++index) {
        const McpServerConfig& server = candidate_mcp.servers[index];
        const std::string reason = validate_mcp_server(server, candidate_mcp, ToolConfig{});
        if (!reason.empty()) {
            erase_keys.push_back(keys[index]);
            err << "ymh: import: skipping mcp server '" << keys[index] << "': " << reason << "\n";
            continue;
        }
        if (original != nullptr) {
            const auto raw = original->find(keys[index]);
            if (raw != original->end() && raw->is_object()) {
                const auto required = raw->find("required");
                if (required != raw->end() && required->is_boolean() && required->get<bool>()) {
                    err << "ymh: import: server '" << keys[index]
                        << "': 'required' is not imported (server starts non-required)\n";
                }
            }
        }
    }

    for (const std::string& key : erase_keys) {
        document["mcp_servers"].erase(key);
    }

    if (!erase_keys.empty()) {
        Config reduced;
        try {
            apply_mcp_servers_object(reduced.mcp, document["mcp_servers"], source);
            candidate_mcp = to_mcp_config(reduced);
        } catch (const ConfigError& error) {
            return fail_import(error.what());
        }
    }

    const std::string backstop = validate_mcp_config(candidate_mcp, ToolConfig{});
    if (!backstop.empty()) {
        return fail_import(backstop);
    }
    return true;
}

bool write_imported_config(const nlohmann::json& document,
                           const std::filesystem::path& global_config, std::ostream& err) {
    const auto fail_import = [&](const std::string& reason) {
        err << "ymh: imported config failed validation: " << redact_secrets(reason)
            << "; writing the default config instead\n";
        return false;
    };

    std::error_code error;
    std::filesystem::create_directories(global_config.parent_path(), error);
    if (error) {
        return fail_import("cannot create '" + global_config.parent_path().string() +
                           "': " + error.message());
    }

    const std::filesystem::path temp = global_config.string() + ".import.tmp";
    const auto                  open_temp = [&]() {
        return ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    };
    int fd = open_temp();
    if (fd < 0 && errno == EEXIST) {
        (void)::unlink(temp.c_str());
        fd = open_temp();
    }
    if (fd < 0) {
        return fail_import("cannot create temp file");
    }

    const std::string body    = document.dump(2) + "\n";
    bool              ok      = true;
    std::size_t       written = 0;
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
        return fail_import("cannot write temp file");
    }

    try {
        Config validation_config;
        apply_jsonc_file(validation_config, temp, /*required=*/true);
    } catch (const ConfigError& error_) {
        (void)::unlink(temp.c_str());
        return fail_import(error_.what());
    }

    // 52-F21: install the validated temp file without ever overwriting an
    // existing config. `link` fails EEXIST, closing the check-then-rename race
    // that a bare `rename` would leave open.
    if (::link(temp.c_str(), global_config.c_str()) != 0) {
        const int link_errno = errno;
        (void)::unlink(temp.c_str());
        if (link_errno == EEXIST) {
            err << "ymh: not importing localcode config: '" << global_config.string()
                << "' already exists\n";
            return false;
        }
        return fail_import("cannot install temp file");
    }
    (void)::unlink(temp.c_str());
    fsync_parent_directory(global_config);
    return true;
}

enum class InstallOutcome { Installed, Exists, Failed };

// 71-D3 / 52-F21: install `source` at `target` without ever replacing an
// existing file. Stage a 0600 temp beside the target, then `link()` it into
// place; `link` fails EEXIST, closing the check-then-write race a bare rename
// would leave open. Symlinks are never followed (the caller rejects them).
InstallOutcome install_file_no_clobber(const std::filesystem::path& source,
                                       const std::filesystem::path& target,
                                       std::string& error) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec) || ec) {
        error = "not a regular file";
        return InstallOutcome::Failed;
    }
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
        error = "cannot create '" + target.parent_path().string() + "': " + ec.message();
        return InstallOutcome::Failed;
    }

    const std::filesystem::path temp = target.string() + ".import.tmp";
    const auto                  open_temp = [&] {
        return ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    };
    int fd = open_temp();
    if (fd < 0 && errno == EEXIST) {
        (void)::unlink(temp.c_str());
        fd = open_temp();
    }
    if (fd < 0) {
        error = "cannot create temp file";
        return InstallOutcome::Failed;
    }

    std::ifstream input{source, std::ios::binary};
    bool          ok = static_cast<bool>(input);
    char          buffer[16384];
    while (ok && (input.read(buffer, static_cast<std::streamsize>(sizeof(buffer))) ||
                  input.gcount() > 0)) {
        const std::streamsize count   = input.gcount();
        std::streamsize       written = 0;
        while (written < count) {
            const ssize_t count_written =
                ::write(fd, buffer + written, static_cast<std::size_t>(count - written));
            if (count_written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = false;
                break;
            }
            written += count_written;
        }
    }
    if (input.bad()) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)::unlink(temp.c_str());
        error = "cannot write temp file";
        return InstallOutcome::Failed;
    }

    if (::link(temp.c_str(), target.c_str()) != 0) {
        const int link_errno = errno;
        (void)::unlink(temp.c_str());
        if (link_errno == EEXIST) {
            return InstallOutcome::Exists;
        }
        error = "cannot install '" + target.string() + "': " + std::strerror(link_errno);
        return InstallOutcome::Failed;
    }
    (void)::unlink(temp.c_str());
    return InstallOutcome::Installed;
}

// Returns true iff at least one file was newly installed into `target`.
bool copy_skill_directory(const std::filesystem::path& source,
                          const std::filesystem::path& target, std::ostream& err) {
    bool            installed_any = false;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(source, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            err << "ymh: note: cannot read skill tree at '" << source.string() << "'\n";
            break;
        }
        std::error_code entry_ec;
        if (it->is_symlink(entry_ec) || entry_ec) {
            continue;
        }
        if (!it->is_regular_file(entry_ec) || entry_ec) {
            continue;
        }
        const std::filesystem::path relative =
            std::filesystem::relative(it->path(), source, entry_ec);
        if (entry_ec) {
            continue;
        }
        std::string          reason;
        const InstallOutcome outcome =
            install_file_no_clobber(it->path(), target / relative, reason);
        if (outcome == InstallOutcome::Installed) {
            installed_any = true;
        } else if (outcome == InstallOutcome::Failed) {
            err << "ymh: note: skipping skill file '" << it->path().string() << "': " << reason
                << "\n";
        }
    }
    return installed_any;
}

} // namespace

std::vector<std::string> daemon_override_flags(const CliInvocation& invocation) {
    std::vector<std::string> flags;
    if (!invocation.model.empty()) {
        flags.emplace_back("--model");
    }
    if (!invocation.endpoint.empty()) {
        flags.emplace_back("--endpoint");
    }
    if (!invocation.provider.empty()) {
        flags.emplace_back("--provider");
    }
    if (!invocation.base_url.empty()) {
        flags.emplace_back("--base-url");
    }
    if (!invocation.api_key_env.empty()) {
        flags.emplace_back("--api-key-env");
    }
    if (!invocation.reasoning_effort.empty()) {
        flags.emplace_back("--reasoning-effort");
    }
    return flags;
}

bool daemon_stop_may_proceed(std::size_t live_supervisors, std::size_t live_automation,
                             std::size_t active_turns, bool force, bool cancel_turns,
                             bool interactive, std::istream& in, std::ostream& out,
                             std::ostream& err, const std::string& workspace_label) {
    if (active_turns > 0) {
        if (!force || !cancel_turns) {
            err << "ymh: " << active_turns
                << " turn(s) in flight; stopping the daemon will cancel them\n"
                << "ymh: pass --force --cancel-turns to confirm\n";
            return false;
        }
        out << "cancelling " << active_turns << " turn(s) in flight\n";
    }
    if (live_supervisors + live_automation == 0) {
        return true;
    }
    if (force) {
        return true;
    }
    out << "project " << workspace_label << " is in use by " << live_supervisors
        << " live supervisor(s) / " << live_automation << " client(s)\n";
    if (!interactive) {
        err << "ymh: refusing to stop a project daemon in use without confirmation; pass --force\n";
        return false;
    }
    out << "Stopping will disconnect them. Continue? [y/N] ";
    out.flush();
    std::string answer;
    std::getline(in, answer);
    const std::size_t first = answer.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return false;
    }
    return std::tolower(static_cast<unsigned char>(answer[first])) == 'y';
}

bool maybe_import_localcode_config(const CliInvocation& invocation,
                                   const std::filesystem::path& global_config, bool interactive,
                                   std::istream& in, std::ostream& out, std::ostream& err) {
    if (invocation.command != CliInvocation::Command::Tui) {
        return false;
    }
    if (!invocation.config_path.empty()) {
        return false;
    }
    std::error_code error;
    if (std::filesystem::exists(global_config.parent_path(), error) && !error) {
        return false;
    }
    const std::filesystem::path localcode = localcode_config_path();
    if (!std::filesystem::exists(localcode, error) || error) {
        return false;
    }
    if (!std::filesystem::is_regular_file(localcode, error) || error) {
        return false;
    }
    if (!interactive) {
        return false;
    }

    std::string                         reason;
    const std::optional<nlohmann::json> localcode_doc = read_localcode_document(localcode, reason);
    if (!localcode_doc.has_value()) {
        err << "ymh: localcode config at " << localcode.string() << " is "
            << redact_secrets(reason) << "; skipping import\n";
        return false;
    }

    out << "ymh: first run — no config at " << global_config.string() << ".\n"
        << "     Found localcode settings at " << localcode.string() << ".\n"
        << "     Import MCP servers, model parameters, API keys, permission rules, and skills?\n"
        << "     [Y/n] ";
    out.flush();
    if (!prompt_import_yes(in, out)) {
        return false;
    }

    std::string                            import_error;
    std::optional<LocalcodeImportResult>   result =
        build_localcode_import(*localcode_doc, import_error);
    if (!result.has_value()) {
        err << "ymh: import failed: " << redact_secrets(import_error)
            << "; writing the default config instead\n";
        return false;
    }

    for (const std::string& note : result->notes) {
        err << "ymh: note: " << redact_secrets(note) << "\n";
    }
    if (!validate_imported_mcp(result->document, *localcode_doc, global_config, err)) {
        return false;
    }
    if (!write_imported_config(result->document, global_config, err)) {
        return false;
    }
    (void)import_localcode_skills(localcode.parent_path(),
                                  global_config.parent_path() / "skills", err);
    return true;
}

std::size_t import_localcode_skills(const std::filesystem::path& localcode_dir,
                                    const std::filesystem::path& skills_root,
                                    std::ostream& err) {
    const std::filesystem::path source = localcode_dir / "skills";
    std::error_code             ec;
    if (!std::filesystem::is_directory(source, ec) || ec) {
        return 0;
    }
    std::filesystem::directory_iterator iterator(source, ec);
    if (ec) {
        return 0;
    }

    std::size_t copied = 0;
    for (const std::filesystem::directory_entry& entry : iterator) {
        std::error_code entry_ec;
        if (entry.is_symlink(entry_ec) || entry_ec) {
            continue;
        }
        if (!entry.is_directory(entry_ec) || entry_ec) {
            continue;
        }
        const std::filesystem::path      skill_md = entry.path() / "SKILL.md";
        // 71-D2/71-I4: a symlinked `SKILL.md` is not a regular file and is not
        // followed (mirrors `copy_skill_directory`'s symlink skip).
        const std::filesystem::file_status skill_status =
            std::filesystem::symlink_status(skill_md, entry_ec);
        if (entry_ec || !std::filesystem::is_regular_file(skill_status)) {
            err << "ymh: note: skipping skill directory '" << entry.path().string()
                << "': no regular SKILL.md\n";
            continue;
        }
        if (copy_skill_directory(entry.path(), skills_root / entry.path().filename(), err)) {
            ++copied;
        }
    }
    return copied;
}

CliInvocation parse_cli(const std::vector<std::string>& args) {
    CLI::App    app{"ymh - terminal coding-agent harness"};
    CliInvocation invocation;

    add_common(app, invocation);

    std::string run_task;
    CLI::App*   run = app.add_subcommand("run", "Run a task headlessly");
    add_common(*run, invocation);
    run->add_option("task", run_task, "Task text")->required();
    run->add_option("--image", invocation.images,
                    "Attach an image file or http(s) URL to the task (repeatable)");

    CLI::App* list = app.add_subcommand("list", "List sessions in the project");
    add_common(*list, invocation);

    std::string show_session;
    CLI::App*   show = app.add_subcommand("show", "Show a session's messages");
    add_common(*show, invocation);
    show->add_option("session", show_session, "Session ID")->required();

    std::string replay_session;
    CLI::App*   replay = app.add_subcommand("replay", "Replay a session's event log");
    add_common(*replay, invocation);
    replay->add_option("session", replay_session, "Session ID")->required();

    std::string fork_session;
    CLI::App*   fork = app.add_subcommand("fork", "Fork a session");
    add_common(*fork, invocation);
    fork->add_option("session", fork_session, "Session ID")->required();

    CLI::App*   daemon = app.add_subcommand("daemon", "Live ymh daemon commands");
    CLI::App*   daemon_list =
        daemon->add_subcommand("list", "List live daemons and their state");
    CLI::App*   daemon_log =
        daemon->add_subcommand("log", "Print the tail of a daemon log");
    std::string daemon_log_target;
    std::size_t daemon_log_lines = 200;
    daemon_log->add_option("target", daemon_log_target,
                           "Project path, title, or project id (default: cwd)");
    daemon_log->add_option("--lines", daemon_log_lines, "Lines to print (0 = all)")
        ->default_val(200);
    CLI::App*   daemon_stop = daemon->add_subcommand("stop", "Stop a daemon");
    std::string daemon_stop_target;
    bool        daemon_stop_force = false;
    daemon_stop->add_option("target", daemon_stop_target,
                            "Project path, title, or project id (default: cwd)");
    daemon_stop->add_flag("--force", daemon_stop_force,
                          "Stop live owners and escalate a wedged daemon (SIGTERM/SIGKILL)");
    bool daemon_stop_cancel_turns = false;
    daemon_stop->add_flag("--cancel-turns", daemon_stop_cancel_turns,
                          "Confirm cancelling in-flight turns (requires --force)");

    CLI::App*   mcp = app.add_subcommand("mcp", "MCP authentication commands");
    CLI::App*   mcp_login = mcp->add_subcommand("login", "Authenticate to an HTTP MCP server");
    std::string mcp_login_server;
    bool        mcp_login_no_browser = false;
    mcp_login->add_option("server", mcp_login_server, "MCP server id (or configured name)")
        ->required();
    mcp_login->add_flag("--no-browser", mcp_login_no_browser,
                        "Print the authorization URL instead of opening a browser");
    CLI::App*   mcp_logout = mcp->add_subcommand("logout", "Clear saved MCP OAuth credentials");
    std::string mcp_logout_server;
    mcp_logout->add_option("server", mcp_logout_server, "MCP server id")->required();

    CLI::App* doctor = app.add_subcommand("doctor", "Diagnose daemon ownership integrity");
    add_common(*doctor, invocation);
    doctor->add_flag("--json", invocation.doctor_json, "Machine-readable JSON output (88 §6.2)");

    CLI::App*   session = app.add_subcommand("session", "Session lifecycle commands");
    CLI::App*   session_prune = session->add_subcommand("prune", "Prune unprompted root sessions");
    bool        session_prune_empty  = false;
    std::size_t session_prune_keep   = 0;
    bool        session_prune_all    = false;
    bool        session_prune_yes    = false;
    bool        session_prune_force  = false;
    bool        session_prune_json   = false;
    std::string session_prune_older;
    std::string session_prune_workspace;
    session_prune->add_flag("--empty", session_prune_empty, "Select unprompted root sessions");
    session_prune->add_option("--keep", session_prune_keep, "Keep the N most-recent sessions");
    session_prune->add_flag("--all", session_prune_all, "Target every registered project");
    session_prune->add_option("--project", session_prune_workspace, "Target one project root");
    session_prune->add_flag("--yes", session_prune_yes, "Apply (default: dry run)");
    session_prune->add_flag("--force", session_prune_force, "Allow the active session");
    session_prune->add_flag("--json", session_prune_json, "Machine-readable output");
    session_prune->add_option("--older-than", session_prune_older, "Deferred in v1")->group("");

    std::string config_action;
    CLI::App*   config = app.add_subcommand("config", "Configuration commands");
    config->add_option("action", config_action, "path");

    std::vector<std::string> reversed(args.rbegin(), args.rend());
    try {
        app.parse(reversed);
    } catch (const CLI::CallForAllHelp&) {
        throw CLI::ParseError(app.help("", CLI::AppFormatMode::All), 0);
    } catch (const CLI::CallForHelp&) {
        throw CLI::ParseError(help_text(app, {run, list, show, replay, fork, daemon, mcp, doctor, session, config}), 0);
    }

    if (invocation.version_requested) {
        invocation.command = CliInvocation::Command::Version;
        return invocation;
    }
    if (run->parsed()) {
        invocation.command = CliInvocation::Command::Run;
        invocation.task    = run_task;
        return invocation;
    }
    if (list->parsed()) {
        invocation.command = CliInvocation::Command::List;
        return invocation;
    }
    if (show->parsed()) {
        invocation.command = CliInvocation::Command::Show;
        invocation.session = show_session;
        return invocation;
    }
    if (replay->parsed()) {
        invocation.command = CliInvocation::Command::Replay;
        invocation.session = replay_session;
        return invocation;
    }
    if (fork->parsed()) {
        invocation.command = CliInvocation::Command::Fork;
        invocation.session = fork_session;
        return invocation;
    }
    if (daemon->parsed()) {
        invocation.command = CliInvocation::Command::Daemon;
        if (daemon_list->parsed()) {
            invocation.daemon_args.emplace_back("list");
        } else if (daemon_log->parsed()) {
            invocation.daemon_args.emplace_back("log");
            if (!daemon_log_target.empty()) {
                invocation.daemon_args.push_back(daemon_log_target);
            }
            invocation.daemon_lines = daemon_log_lines;
        } else if (daemon_stop->parsed()) {
            invocation.daemon_args.emplace_back("stop");
            if (!daemon_stop_target.empty()) {
                invocation.daemon_args.push_back(daemon_stop_target);
            }
            invocation.daemon_force = daemon_stop_force;
            invocation.daemon_cancel_turns = daemon_stop_cancel_turns;
        }
        return invocation;
    }
    if (mcp->parsed()) {
        invocation.command = CliInvocation::Command::Mcp;
        if (mcp_login->parsed()) {
            invocation.mcp_action = "login";
            invocation.mcp_server = mcp_login_server;
            invocation.mcp_no_browser = mcp_login_no_browser;
        } else if (mcp_logout->parsed()) {
            invocation.mcp_action = "logout";
            invocation.mcp_server = mcp_logout_server;
        }
        return invocation;
    }
    if (doctor->parsed()) {
        invocation.command = CliInvocation::Command::Doctor;
        return invocation;
    }
    if (session->parsed()) {
        invocation.command = CliInvocation::Command::Session;
        invocation.session_empty = session_prune_empty;
        invocation.session_keep_set = session_prune->count("--keep") > 0;
        invocation.session_keep = session_prune_keep;
        invocation.session_all = session_prune_all;
        invocation.session_yes = session_prune_yes;
        invocation.session_force = session_prune_force;
        invocation.session_json = session_prune_json;
        invocation.session_older_than = session_prune->count("--older-than") > 0;
        if (!session_prune_workspace.empty()) {
            invocation.workspace = session_prune_workspace;
        }
        return invocation;
    }
    if (config->parsed()) {
        invocation.command = CliInvocation::Command::Config;
        if (!config_action.empty()) {
            invocation.config_args.push_back(config_action);
        }
        return invocation;
    }
    invocation.command = CliInvocation::Command::Tui;
    return invocation;
}

CliInvocation parse_cli(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc > 0 ? argc - 1 : 0));
    for (int index = 1; index < argc; ++index) {
        args.emplace_back(argv[index]);
    }
    return parse_cli(args);
}

int run_cli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err) {
    if (contains_host_flag(args)) {
        return run_host_command(args, out, err);
    }

    CliInvocation invocation;
    try {
        invocation = parse_cli(args);
    } catch (const CLI::ParseError& parse_error) {
        const int exit_code = parse_error.get_exit_code();
        if (exit_code == 0) {
            out << parse_error.what() << '\n';
        } else {
            err << parse_error.what() << '\n';
        }
        return exit_code;
    }

    if (invocation.command == CliInvocation::Command::Version) {
        out << "ymh " << YMH_VERSION << '\n';
        return 0;
    }

    if (invocation.command == CliInvocation::Command::Config) {
        return run_config_command(invocation, out, err);
    }

    const std::filesystem::path root = resolve_workspace(invocation);
    const bool import_interactive =
        ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
    (void)maybe_import_localcode_config(invocation, default_global_config_path(),
                                        import_interactive, std::cin, out, err);
    scaffold_for_invocation(invocation, root);

    Config config;
    if (command_loads_config(invocation.command)) {
        try {
            config = load_invocation_config(invocation, root);
        } catch (const ConfigError& config_error) {
            err << "ymh: " << config_error.what() << '\n';
            return 2;
        }

        LoggingOptions logging;
        logging.level = parse_log_level(config.logging.level).value_or(LogLevel::Info);
        logging.log_prompts = config.logging.log_prompts;
        logging.color       = ::isatty(::fileno(stderr)) != 0;
        init_logging(logging);
    }

    switch (invocation.command) {
        case CliInvocation::Command::Tui: {
            // 22 §6.3 (SW16): `--new` beats `--resume`; a fresh session starts
            // and the ignored `--resume` is reported.
            std::string resume = invocation.session;
            if (invocation.new_session && !resume.empty()) {
                err << "ymh: --new takes precedence over --resume; ignoring --resume\n";
                resume.clear();
            }
            return run_supervisor_entry(root, config, effective_global_config(invocation),
                                        invocation.verbose, resume,
                                        invocation.new_session, err);
        }

        case CliInvocation::Command::Run: {
            try {
                std::unique_ptr<WorkspaceRegistry> reader =
                    WorkspaceRegistry::openReadOnly(default_registry_config());
                const std::optional<std::filesystem::path> canonical = canonicalize(root);
                if (canonical.has_value()) {
                    const std::optional<WorkspaceRecord> row =
                        reader->findByCanonicalPath(*canonical);
                    if (row.has_value() && row->host.has_value() &&
                        reader->probeLiveness(row->id) == HostLiveness::Live) {
                        const std::vector<std::string> overrides =
                            daemon_override_flags(invocation);
                        if (!overrides.empty()) {
                            err << "ymh: cannot apply ";
                            for (std::size_t index = 0; index < overrides.size(); ++index) {
                                if (index != 0) {
                                    err << ", ";
                                }
                                err << overrides[index];
                            }
                            err << " to the running daemon for '" << root.string()
                                << "'; stop it (`ymh daemon stop`) and retry\n";
                            return 2;
                        }
                        std::unique_ptr<WorkspaceRegistry> writer =
                            WorkspaceRegistry::open(default_registry_config());
                        return run_via_daemon(*writer, *row, effective_global_config(invocation),
                                              invocation.task, invocation.images,
                                              invocation.session, out, err);
                    }
                    if (row.has_value() && row->host.has_value() &&
                        reader->probeLiveness(row->id) == HostLiveness::Remote) {
                        err << "ymh: project daemon is running on another host; "
                               "stop it there and retry\n";
                        return 2;
                    }
                }
            } catch (const std::exception&) {
            }

            HeadlessOptions options;
            options.workspace = root;
            options.task      = invocation.task;
            options.images    = invocation.images;
            options.config    = config;
            options.verbose   = invocation.verbose;
            options.out       = &out;
            options.err       = &err;
            if (!invocation.session.empty()) {
                options.resume = SessionId{invocation.session};
            }
            const HeadlessResult result = run_headless(options);
            return result.exit_code;
        }

        case CliInvocation::Command::List:
            return session_list(root, out, err);

        case CliInvocation::Command::Show:
            return session_show(root, invocation.session, out, err);

        case CliInvocation::Command::Replay:
            return session_replay(root, invocation.session, out, err);

        case CliInvocation::Command::Fork:
            return session_fork(root, invocation.session, out, err);

        case CliInvocation::Command::Daemon:
            if (!invocation.daemon_args.empty() && invocation.daemon_args[0] == "log") {
                return run_workspace_log(invocation.daemon_args, invocation.daemon_lines,
                                         out, err);
            }
            if (!invocation.daemon_args.empty() && invocation.daemon_args[0] == "stop") {
                return run_daemon_stop(invocation.daemon_args, invocation.daemon_force,
                                       invocation.daemon_cancel_turns, out, err);
            }
            return run_workspace_command(invocation.daemon_args, out, err);

        case CliInvocation::Command::Mcp:
            return run_mcp_command(invocation, config, out, err);

        case CliInvocation::Command::Doctor: {
            DoctorOptions options;
            options.json = invocation.doctor_json;
            options.workspace = invocation.workspace;
            return run_doctor(options, out, err);
        }

        case CliInvocation::Command::Session: {
            if (invocation.session_older_than) {
                err << "session prune: --older-than is not supported in v1\n";
                return 2;
            }
            PruneOptions prune;
            prune.empty = invocation.session_empty;
            if (invocation.session_keep_set) {
                prune.keep = invocation.session_keep;
            }
            if (!invocation.workspace.empty()) {
                prune.workspace = std::filesystem::path{invocation.workspace};
            }
            prune.all   = invocation.session_all;
            prune.yes   = invocation.session_yes;
            prune.force = invocation.session_force;
            prune.json  = invocation.session_json;
            return session_prune(prune, out, err);
        }

        case CliInvocation::Command::Config:
            return run_config_command(invocation, out, err);

        case CliInvocation::Command::Version:
            out << "ymh " << YMH_VERSION << '\n';
            return 0;
    }
    return 2;
}

int run_cli(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc > 0 ? argc - 1 : 0));
    for (int index = 1; index < argc; ++index) {
        args.emplace_back(argv[index]);
    }
    return run_cli(args, std::cout, std::cerr);
}

} // namespace ymh
