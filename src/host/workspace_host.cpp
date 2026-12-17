#include "ymh/host/workspace_host.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <asio.hpp>

#include "ymh/agent/agent_registry.hpp"
#include "ymh/agent/turn_executor.hpp"
#include "ymh/agent/workspace_runtime.hpp"
#include "ymh/core/thread_name.hpp"
#include "ymh/cli/wiring.hpp"
#include "ymh/config/config.hpp"
#include "ymh/core/event.hpp"
#include "ymh/core/version.hpp"
#include "ymh/execution/asio_executor.hpp"
#include "ymh/host/core_dump.hpp"
#include "ymh/execution/environment.hpp"
#include "ymh/host/host_launcher.hpp"
#include "ymh/host/host_runtime.hpp"
#include "ymh/host/runtime_paths.hpp"
#include "ymh/permission/permission_broker.hpp"
#include "ymh/permission/permission_transport.hpp"
#include "ymh/policy/permission_policy.hpp"
#include "ymh/registry/liveness.hpp"
#include "ymh/session/checkpoints.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/session/session_manager.hpp"
#include "ymh/transport/host_connection.hpp"
#include "ymh/transport/protocol_server.hpp"
#include "ymh/transport/transport_server.hpp"

namespace ymh {
namespace {

using protocol::HostConnection;
using protocol::ProtocolServer;
using protocol::TransportServer;

// Adapts `ProtocolServer` + `TransportServer` to the broker's narrow port
// (permission_transport.hpp). Both calls marshal onto the transport io thread;
// `attach` is called once after the construction cycle completes.
class TransportServerAdapter final : public PermissionTransport {
public:
    void attach(ProtocolServer& server, TransportServer& transport) {
        server_    = &server;
        transport_ = &transport;
    }

    bool broadcast_permission_request(protocol::PermissionRequest request) override {
        if (transport_ == nullptr || server_ == nullptr) {
            return false;
        }
        return transport_->post([server = server_, request = std::move(request)]() mutable {
            if (server != nullptr) {
                server->onPermissionRequest(request);
            }
        });
    }

    bool broadcast_permission_resolved(protocol::PermissionResolvedNotice notice) override {
        if (transport_ == nullptr || server_ == nullptr) {
            return false;
        }
        return transport_->post([server = server_, notice = std::move(notice)]() mutable {
            if (server != nullptr) {
                server->onPermissionResolved(notice);
            }
        });
    }

    bool schedule_after(std::chrono::milliseconds delay, std::function<void()> fn) override {
        if (transport_ == nullptr) {
            return false;
        }
        asio::io_context* io = &transport_->io();
        return transport_->post([io, delay, fn = std::move(fn)]() {
            auto timer = std::make_shared<asio::steady_timer>(*io);
            timer->expires_after(delay);
            timer->async_wait([timer, fn](const std::error_code& error) {
                if (!error && fn) {
                    fn();
                }
            });
        });
    }

private:
    ProtocolServer*  server_    = nullptr;
    TransportServer* transport_ = nullptr;
};

std::int32_t host_pid() noexcept { return static_cast<std::int32_t>(::getpid()); }

void write_self_ignoring_gitignore(const std::filesystem::path& directory) {
    const std::filesystem::path path = directory / ".gitignore";
    std::error_code             error;
    if (std::filesystem::exists(path, error)) {
        return;
    }
    std::ofstream(path, std::ios::binary) << "*\n";
}

void close_extra_fds(int keep_fd = -1) {
    DIR* directory = ::opendir("/proc/self/fd");
    if (directory == nullptr) {
        return;
    }
    const int        directory_fd = ::dirfd(directory);
    std::vector<int> fds;
    while (dirent* entry = ::readdir(directory)) {
        const int fd = std::atoi(entry->d_name);
        if (fd > STDERR_FILENO && fd != directory_fd && fd != keep_fd) {
            fds.push_back(fd);
        }
    }
    ::closedir(directory);
    for (const int fd : fds) {
        ::close(fd);
    }
}

// 69-D2: the pre-exec child writes a single bounded line to the diagnostic pipe
// before `_exit`; only `write(2)` is used and errors are ignored (a dropped
// diagnostic must never turn a startup failure into a different one).
void write_child_diagnostic(int fd, const char* text) noexcept {
    if (fd < 0 || text == nullptr) {
        return;
    }
    const std::size_t length = std::strlen(text);
    std::size_t       offset = 0;
    while (offset < length) {
        const ssize_t written = ::write(fd, text + offset, length - offset);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

constexpr std::size_t kMaxChildDiagnosticBytes = 1024;
// 69-D8: the cause is found by scanning this bounded window of the daemon's log
// sink (content, not position). The window is larger than the 69-D10 context
// bound so a cause line followed by benign shutdown noise is still found.
constexpr std::size_t kMaxLogScanBytes          = 256 * 1024;
constexpr std::size_t kMaxLogTailLines          = 4;
constexpr std::size_t kMaxLogTailLineBytes      = 240;
constexpr std::size_t kMaxLogTailBytes          = 512;
// 69-D8: every daemon-side startup diagnostic is emitted with this prefix.
constexpr std::string_view kHostDiagnosticPrefix = "ymh --host: ";

// 69-D7: the supervisor reads the pipe read end once, on the reaped path. The
// fd is non-blocking, so a lingering writer yields EAGAIN rather than a stall.
std::string read_child_diagnostic(int fd) {
    if (fd < 0) {
        return {};
    }
    std::string out;
    char        buffer[256];
    while (out.size() < kMaxChildDiagnosticBytes) {
        const ssize_t count = ::read(fd, buffer, sizeof buffer);
        if (count > 0) {
            out.append(buffer, static_cast<std::size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    const std::size_t newline = out.find('\n');
    if (newline != std::string::npos) {
        out.resize(newline);
    }
    return out;
}

// 69-D6/69-D12: a conservative marker set. A line carrying a credential-shaped
// key is masked **in place** — from the first marker to the end of the line —
// rather than dropped, so a `ymh --host:` diagnostic that names a marker is
// still selectable as the cause (69-I1). Returns the line unchanged when no
// marker is present.
std::string redact_secrets(std::string line) {
    static const char* const kMarkers[] = {"api_key",    "api-key", "apikey",
                                           "authorization", "bearer ", "secret",
                                           "password",   "passwd",  "credential",
                                           "token="};
    std::string lowered = line;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    std::size_t first = std::string::npos;
    for (const char* marker : kMarkers) {
        const std::size_t position = lowered.find(marker);
        if (position != std::string::npos &&
            (first == std::string::npos || position < first)) {
            first = position;
        }
    }
    if (first == std::string::npos) {
        return line;
    }
    line.resize(first);
    line += "[redacted]";
    return line;
}

// 69-D6/69-D10/69-D12: split the raw tail into non-empty, redacted, per-line-
// bounded lines. Marker-bearing lines are masked, never dropped; position is
// preserved so the caller selects the cause by content and the context by
// position.
std::vector<std::string> sanitize_log_lines(const std::string& raw) {
    std::vector<std::string> lines;
    std::string              line;
    const auto               flush = [&lines, &line]() {
        if (line.empty()) {
            return;
        }
        std::string redacted = redact_secrets(line);
        if (redacted.size() > kMaxLogTailLineBytes) {
            redacted.resize(kMaxLogTailLineBytes);
        }
        lines.push_back(std::move(redacted));
        line.clear();
    };
    for (const char character : raw) {
        if (character == '\n') {
            flush();
        } else if (character != '\r') {
            line.push_back(character);
        }
    }
    flush();
    return lines;
}

std::vector<std::string> read_log_sink_lines(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return {};
    }
    stream.seekg(0, std::ios::end);
    const std::streamoff size = stream.tellg();
    const std::streamoff want =
        std::min<std::streamoff>(size, static_cast<std::streamoff>(kMaxLogScanBytes));
    if (want <= 0) {
        return {};
    }
    stream.seekg(size - want, std::ios::beg);
    std::string raw(static_cast<std::size_t>(want), '\0');
    stream.read(raw.data(), static_cast<std::streamsize>(want));
    raw.resize(static_cast<std::size_t>(stream.gcount()));
    return sanitize_log_lines(raw);
}

// 69-D8: the cause is selected by content, never by position. The dynamic
// loader's `error while loading shared libraries` line wins; otherwise the last
// daemon startup diagnostic (`ymh --host:`) wins. Position picks only context.
std::optional<std::size_t> select_primary_cause(const std::vector<std::string>& lines) {
    std::optional<std::size_t> loader;
    std::optional<std::size_t> daemon;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (lines[index].find("error while loading shared libraries") != std::string::npos) {
            loader = index;
        }
        if (lines[index].find(kHostDiagnosticPrefix) != std::string::npos) {
            daemon = index;
        }
    }
    return loader.has_value() ? loader : daemon;
}

std::string without_host_diagnostic_prefix(const std::string& line) {
    const std::size_t position = line.find(kHostDiagnosticPrefix);
    if (position == std::string::npos) {
        return line;
    }
    return line.substr(position + kHostDiagnosticPrefix.size());
}

// 69-D4: human-readable name for the daemon's own startup diagnostic.
const char* runtime_error_name(WorkspaceRuntimeErrorCode code) noexcept {
    switch (code) {
        case WorkspaceRuntimeErrorCode::WorkspaceMissing:
            return "WorkspaceMissing";
        case WorkspaceRuntimeErrorCode::StoreUnavailable:
            return "StoreUnavailable";
        case WorkspaceRuntimeErrorCode::WorkspaceBusy:
            return "WorkspaceBusy";
        case WorkspaceRuntimeErrorCode::ProviderSetupFailed:
            return "ProviderSetupFailed";
        case WorkspaceRuntimeErrorCode::Internal:
            return "Internal";
    }
    return "Unknown";
}

std::string describe_host_exit(int status);

// 69-D4/69-D7/69-D9/69-D10: the readiness body is the code text plus a
// multi-line, labelled block. The cause leads on its own `reason:` line; the
// bounded, redacted log context follows under `recent daemon log:` with its
// newlines preserved. The pipe (pre-exec failure) is authoritative and the log
// is never mixed in beside it.
std::string startup_failure_reason(int status, int diagnostic_fd,
                                   const std::filesystem::path& log_sink) {
    const std::string pipe_reason = read_child_diagnostic(diagnostic_fd);
    std::string       body        = describe_host_exit(status);
    if (!pipe_reason.empty()) {
        body += "\n  reason: " + pipe_reason;
        return body;
    }

    const std::vector<std::string> lines = read_log_sink_lines(log_sink);
    const std::optional<std::size_t> cause = select_primary_cause(lines);
    if (cause.has_value()) {
        body += "\n  reason: " + without_host_diagnostic_prefix(lines[*cause]);
    }

    std::vector<std::string> context;
    std::size_t              context_bytes = 0;
    for (std::size_t index = lines.size(); index-- > 0;) {
        if (context.size() >= kMaxLogTailLines) {
            break;
        }
        if (cause.has_value() && index == *cause) {
            continue;
        }
        if (context_bytes + lines[index].size() > kMaxLogTailBytes) {
            break;
        }
        context_bytes += lines[index].size();
        context.push_back(lines[index]);
    }
    std::reverse(context.begin(), context.end());
    if (!context.empty()) {
        body += "\n  recent daemon log:";
        for (const std::string& line : context) {
            body += "\n    " + line;
        }
    }
    const std::size_t candidates = lines.size() - (cause.has_value() ? 1u : 0u);
    if (candidates > context.size()) {
        std::string log_path = log_sink.string();
        if (log_path.size() > kMaxLogTailLineBytes) {
            log_path.resize(kMaxLogTailLineBytes);
        }
        body += "\n  daemon log: " + log_path;
    }
    return body;
}

std::unique_ptr<HostConnection> connect_to(const std::filesystem::path& socket_path) {
    auto connection = std::make_unique<HostConnection>();
    connection->connect(socket_path.string());
    [[maybe_unused]] const protocol::HelloResult hello =
        connection->handshake(protocol::ServerProfile::Interactive,
                              protocol::ClientInstanceId{generate_uuid_v4()});
    return connection;
}

// 76-D3: the per-step budget is capped by whatever remains of the overall
// attach deadline, so a slow earlier phase cannot overflow the hard ceiling.
std::chrono::milliseconds remaining_until(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        return std::chrono::milliseconds{0};
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
}

// D20.7: never trust a socket just because it answers. The hello must name the
// registry row's workspace and boot nonce; a reused/stale socket throws
// `AttachRejected` so the caller re-enters discovery instead of binding a model
// to the wrong daemon.
std::unique_ptr<HostConnection> connect_checked(const std::filesystem::path& socket_path,
                                                const WorkspaceId&           workspace,
                                                const HostBootId&            boot_id,
                                                const AttachIdentity&        identity,
                                                const AttachBudget&          budget,
                                                std::chrono::steady_clock::time_point deadline,
                                                const std::string& config_digest) {
    auto connection = std::make_unique<HostConnection>();
    connection->connect(socket_path.string(), std::min(budget.connect, remaining_until(deadline)));
    const protocol::HelloResult hello =
        connection->handshake(protocol::profile_for_role(identity.role),
                              identity.client_instance, identity.role,
                              std::min(budget.handshake, remaining_until(deadline)),
                              config_digest);
    if (!protocol::names_live_daemon(hello, protocol::WorkspaceId{workspace.value},
                                     protocol::HostBootId{boot_id.value})) {
        connection->close();
        throw HostError(protocol::HostErrorCode::AttachRejected,
                        "attach identity mismatch at " + socket_path.string());
    }
    return connection;
}

// 69-D13: name the signal a killed daemon died from; a signal number outside
// this list falls back to a numeric form in `describe_host_exit`.
const char* signal_name(int number) noexcept {
    switch (number) {
        case SIGHUP:
            return "SIGHUP";
        case SIGINT:
            return "SIGINT";
        case SIGQUIT:
            return "SIGQUIT";
        case SIGILL:
            return "SIGILL";
        case SIGTRAP:
            return "SIGTRAP";
        case SIGABRT:
            return "SIGABRT";
        case SIGBUS:
            return "SIGBUS";
        case SIGFPE:
            return "SIGFPE";
        case SIGKILL:
            return "SIGKILL";
        case SIGUSR1:
            return "SIGUSR1";
        case SIGSEGV:
            return "SIGSEGV";
        case SIGUSR2:
            return "SIGUSR2";
        case SIGPIPE:
            return "SIGPIPE";
        case SIGALRM:
            return "SIGALRM";
        case SIGTERM:
            return "SIGTERM";
        default:
            return nullptr;
    }
}

std::string describe_host_exit(int status) {
    // 69-D13/69-I14: `ForkExecLauncher::tryReap` encodes a signal death as
    // 128 + WTERMSIG; name it instead of returning a bare number. A normal
    // `exit(128+n)` is indistinguishable through the int seam and renders the
    // same way (recorded, accepted).
    if (status > 128 && status <= 128 + 64) {
        const int   number = status - 128;
        const char* name   = signal_name(number);
        const std::string cause =
            name != nullptr ? std::string(name) : "signal " + std::to_string(number);
        return "exit code " + std::to_string(status) + " (killed by " + cause + ")";
    }
    switch (static_cast<HostExitCode>(status)) {
        case HostExitCode::Ok:
            return "exited cleanly";
        case HostExitCode::WorkspaceBusy:
            return "another daemon holds the workspace lock (WorkspaceBusy)";
        case HostExitCode::WorkspaceMissing:
            return "the workspace root is missing (WorkspaceMissing)";
        case HostExitCode::StoreOpenFailed:
            return "the session store could not be opened (StoreOpenFailed)";
        case HostExitCode::RegistryFailed:
            return "the shared registry could not be opened (RegistryFailed)";
        case HostExitCode::SocketBindFailed:
            return "the daemon socket could not be bound (SocketBindFailed)";
        case HostExitCode::SocketPathTooLong:
            return "the daemon socket path is too long (SocketPathTooLong)";
        case HostExitCode::StartupRejected:
            return "startup was rejected (StartupRejected)";
        case HostExitCode::Internal:
            return "an internal error occurred (Internal)";
    }
    return "exit code " + std::to_string(status);
}

} // namespace

protocol::ShutdownReason to_protocol(ShutdownReason reason) noexcept {
    switch (reason) {
        case ShutdownReason::ClientRequest:
            return protocol::ShutdownReason::ClientRequest;
        case ShutdownReason::Signal:
            return protocol::ShutdownReason::Signal;
        case ShutdownReason::StartupFailure:
            return protocol::ShutdownReason::StartupFailure;
        case ShutdownReason::LastSupervisor:
            return protocol::ShutdownReason::LastSupervisor;
        case ShutdownReason::NoOwners:
            return protocol::ShutdownReason::NoOwners;
        case ShutdownReason::DaemonStop:
            return protocol::ShutdownReason::DaemonStop;
    }
    return protocol::ShutdownReason::ClientRequest;
}

ShutdownReason from_protocol(protocol::ShutdownReason reason) noexcept {
    switch (reason) {
        case protocol::ShutdownReason::ClientRequest:
            return ShutdownReason::ClientRequest;
        case protocol::ShutdownReason::Signal:
            return ShutdownReason::Signal;
        case protocol::ShutdownReason::StartupFailure:
            return ShutdownReason::StartupFailure;
        case protocol::ShutdownReason::LastSupervisor:
            return ShutdownReason::LastSupervisor;
        case protocol::ShutdownReason::NoOwners:
            return ShutdownReason::NoOwners;
        case protocol::ShutdownReason::DaemonStop:
            return ShutdownReason::DaemonStop;
    }
    return ShutdownReason::ClientRequest;
}

class WorkspaceHost::Impl {
public:
    explicit Impl(HostConfig config) : config_(std::move(config)) {}

    ~Impl() {
        requestWatchdogStop();
        if (watchdog_thread_.joinable()) {
            watchdog_thread_.join();
        }
    }

    HostExitCode run() {
        // 16 §2.5 step 1' (N3-H1/G1): reject before any state (no chdir, no
        // store, no claimHost) so no H21 releaseHost is owed. `foreground` is
        // exempt; both opt-out arms are rejected.
        if (!config_.foreground && !owner_watchdog_armed(config_)) {
            std::fprintf(stderr,
                         "ymh --host: startup rejected: owner watchdog is not armed "
                         "(require_owner=%d watchdog_disabled=%d)\n",
                         config_.require_owner ? 1 : 0, config_.watchdog_disabled ? 1 : 0);
            return HostExitCode::StartupRejected;
        }
        HostExitCode code = HostExitCode::Internal;
        try {
            code = startup();
        } catch (const std::exception&) {
            code = HostExitCode::Internal;
        }
        if (code != HostExitCode::Ok) {
            cleanupStartupFailure();
            restoreCwd();
            state_.store(protocol::HostState::Failed);
            return code;
        }

        code = HostExitCode::Internal;
        try {
            code = serve();
        } catch (const std::exception&) {
            cleanupStartupFailure();
            restoreCwd();
            state_.store(protocol::HostState::Failed);
            return HostExitCode::Internal;
        }
        restoreCwd();
        return code;
    }

    void requestShutdown(ShutdownReason reason) noexcept {
        {
            std::lock_guard<std::mutex> lock(shutdown_mutex_);
            if (shutdown_requested_) {
                return;
            }
            shutdown_requested_ = true;
            shutdown_reason_    = reason;
        }
        state_.store(protocol::HostState::Draining);
        if (host_runtime_ != nullptr) {
            host_runtime_->setState(protocol::HostState::Draining);
        }
        shutdown_cv_.notify_all();
    }

    [[nodiscard]] protocol::HostState state() const noexcept { return state_.load(); }
    [[nodiscard]] WorkspaceId workspace() const noexcept { return config_.workspace; }
    [[nodiscard]] HostBootId bootId() const noexcept { return boot_id_; }
    [[nodiscard]] HostPid pid() const noexcept { return pid_; }
    [[nodiscard]] const std::filesystem::path& socketPath() const noexcept {
        return config_.socket_path;
    }

    [[nodiscard]] SessionManager& sessions() { return runtime_->sessions(); }
    [[nodiscard]] WorkspaceRegistry& registry() { return *registry_; }
    [[nodiscard]] SessionStore& store() { return runtime_->store(); }
    [[nodiscard]] ExecutionEnvironment& environment() { return runtime_->environment(); }
    [[nodiscard]] ResourceGovernor& caps() { return runtime_->governor(); }

    [[nodiscard]] std::size_t attachedClients() const noexcept {
        return protocol_ != nullptr ? protocol_->attachedClients() : 0;
    }

    [[nodiscard]] bool ownerless() const noexcept { return escalation_armed_.load(); }

    [[nodiscard]] std::shared_ptr<const std::vector<SupervisorId>> freshOwnerSnapshot() const {
        return ownerSnapshot();
    }

    void activateSession(SessionId session) {
        if (host_runtime_ != nullptr) {
            host_runtime_->activateSession(session);
        }
        active_session_ = std::move(session);
    }

    void suspendSession(SessionId session) noexcept {
        if (host_runtime_ != nullptr) {
            try {
                host_runtime_->suspendSession(session);
            } catch (const std::exception&) {
            }
        }
        if (active_session_.has_value() && active_session_->value == session.value) {
            active_session_.reset();
        }
    }

    [[nodiscard]] std::optional<SessionId> activeSession() const noexcept {
        return active_session_;
    }

    protocol::ClientId onClientAttached(protocol::ClientId id) {
        attached_clients_.fetch_add(1);
        return id;
    }

    void onClientDetached(protocol::ClientId) noexcept {
        const std::size_t current = attached_clients_.load();
        if (current > 0) {
            attached_clients_.fetch_sub(1);
        }
    }

private:
    HostExitCode startup();
    HostExitCode serve();
    HostExitCode coordinator();

    void cleanupStartupFailure();
    void restoreCwd();
    void forwardEvent(const EventRecord& record);
    void forwardLiveEvent(const Event& event);
    void forwardNotification(const SessionId& session, std::string detail);
    void forwardHandoffNotice(const SessionId& session, std::string detail);
    void armSignals();
    void armHeartbeat();
    void armLeaseRenewal();
    void armOwnerWatchdog();
    void requestWatchdogStop() noexcept;
    void ownerWatchdogLoop();
    void publishOwnerSnapshot(std::shared_ptr<const std::vector<SupervisorId>> snapshot);
    [[nodiscard]] std::shared_ptr<const std::vector<SupervisorId>> ownerSnapshot() const;
    void cancelTimersAndSignals();
    void unlinkSocketIfOwned();
    [[nodiscard]] bool ensureWorkspaceRegistered();

    [[nodiscard]] static HostExitCode mapRuntimeError(WorkspaceRuntimeErrorCode code) noexcept;
    [[nodiscard]] static HostExitCode mapTransportError(protocol::HostErrorCode code) noexcept;

    HostConfig            config_;
    std::filesystem::path canonical_root_;
    std::filesystem::path saved_cwd_;
    bool                  chdir_done_ = false;
    bool                  db_preexisted_ = false;
    std::optional<ProjectRecord> project_;

    HostBootId   boot_id_;
    HostClaim    claim_;
    std::int32_t pid_ = 0;

    asio::io_context                  io_;
    std::unique_ptr<AsioExecutor>     executor_;

    std::unique_ptr<GrantStore>             grant_store_;
    std::unique_ptr<CheckpointStore>        checkpoints_;
    std::unique_ptr<WorkspaceRuntime>       runtime_;
    std::unique_ptr<WorkspaceRegistry>      registry_;
    std::unique_ptr<TransportServerAdapter> permission_adapter_;
    std::unique_ptr<TurnExecutor>           turns_;
    std::unique_ptr<PermissionBroker>       broker_;
    std::unique_ptr<HostRuntime>            host_runtime_;
    std::unique_ptr<ProtocolServer>         protocol_;
    std::unique_ptr<TransportServer>        transport_;

    std::unique_ptr<asio::signal_set>    signals_;
    std::unique_ptr<asio::steady_timer>  heartbeat_timer_;
    std::unique_ptr<asio::steady_timer>  lease_timer_;

    std::atomic<protocol::HostState> state_{protocol::HostState::Starting};
    std::optional<ino_t>             own_socket_inode_;

    std::mutex              shutdown_mutex_;
    std::condition_variable shutdown_cv_;
    bool                    shutdown_requested_ = false;
    ShutdownReason          shutdown_reason_    = ShutdownReason::ClientRequest;

    std::atomic<std::size_t> attached_clients_{0};
    std::optional<SessionId> active_session_;

    // Owner watchdog (16 §5.1). The two liveness atomics are written on the io
    // thread by the ProtocolServer sink and read by the watchdog thread.
    std::atomic<std::size_t>                           live_owner_count_{0};
    std::atomic<std::chrono::steady_clock::time_point> last_owner_frame_mono_{};
    std::atomic<bool>                                  watchdog_stop_{false};
    std::atomic<bool>                                  escalation_armed_{false};
    std::mutex                                         watchdog_mutex_;
    std::condition_variable                            watchdog_cv_;
    std::thread                                        watchdog_thread_;
    std::optional<std::chrono::steady_clock::time_point> ownerless_since_;
    std::chrono::steady_clock::time_point               escalation_deadline_{};
    mutable std::mutex                                  snapshot_mutex_;
    std::shared_ptr<const std::vector<SupervisorId>>    fresh_owner_snapshot_{
        std::make_shared<const std::vector<SupervisorId>>()};
};

HostExitCode WorkspaceHost::Impl::mapRuntimeError(WorkspaceRuntimeErrorCode code) noexcept {
    switch (code) {
        case WorkspaceRuntimeErrorCode::WorkspaceMissing:
            return HostExitCode::WorkspaceMissing;
        case WorkspaceRuntimeErrorCode::StoreUnavailable:
            return HostExitCode::StoreOpenFailed;
        case WorkspaceRuntimeErrorCode::WorkspaceBusy:
            return HostExitCode::WorkspaceBusy;
        case WorkspaceRuntimeErrorCode::ProviderSetupFailed:
        case WorkspaceRuntimeErrorCode::Internal:
            return HostExitCode::StartupRejected;
    }
    return HostExitCode::StartupRejected;
}

HostExitCode WorkspaceHost::Impl::mapTransportError(protocol::HostErrorCode code) noexcept {
    switch (code) {
        case protocol::HostErrorCode::AlreadyRunning:
            return HostExitCode::WorkspaceBusy;
        case protocol::HostErrorCode::SocketPathTooLong:
            return HostExitCode::SocketPathTooLong;
        case protocol::HostErrorCode::SocketUnavailable:
        default:
            return HostExitCode::SocketBindFailed;
    }
}

bool WorkspaceHost::Impl::ensureWorkspaceRegistered() {
    if (registry_->findById(config_.workspace).has_value()) {
        return true;
    }
    if (const std::optional<WorkspaceRecord> existing =
            registry_->findByCanonicalPath(canonical_root_);
        existing.has_value()) {
        return existing->id == config_.workspace;
    }
    try {
        const WorkspaceRecord record =
            registry_->registerWorkspace(canonical_root_, canonical_root_.filename().string());
        config_.workspace = record.id;
        return true;
    } catch (const std::exception& register_error) {
        std::fprintf(stderr, "ymh --host: registerWorkspace failed: %s\n", register_error.what());
        return false;
    }
}

HostExitCode WorkspaceHost::Impl::startup() {
    std::error_code error;
    if (!std::filesystem::is_directory(config_.workspace_root, error)) {
        return HostExitCode::WorkspaceMissing;
    }
    canonical_root_ = std::filesystem::canonical(config_.workspace_root, error);
    if (error) {
        return HostExitCode::WorkspaceMissing;
    }

    const bool socket_was_default = config_.socket_path.empty();
    if (config_.socket_path.empty()) {
        try {
            config_.socket_path = local_host_socket_path(config_.workspace.value);
        } catch (const std::exception& socket_error) {
            std::fprintf(stderr, "ymh --host: cannot resolve socket path: %s\n",
                         socket_error.what());
            return HostExitCode::StartupRejected;
        }
    }
    if (config_.log_sink.empty()) {
        config_.log_sink = workspace_log_path(canonical_root_);
    }

    struct sockaddr_un probe_address {};
    if (config_.socket_path.string().size() >= sizeof(probe_address.sun_path)) {
        return HostExitCode::SocketPathTooLong;
    }

    saved_cwd_ = std::filesystem::current_path(error);
    if (error) {
        saved_cwd_.clear();
        error.clear();
    }
    if (::chdir(canonical_root_.c_str()) != 0) {
        const int saved = errno;
        std::fprintf(stderr, "ymh --host: startup rejected: chdir to %s failed: %s\n",
                     canonical_root_.c_str(), std::strerror(saved));
        return HostExitCode::StartupRejected;
    }
    chdir_done_ = true;

    const std::filesystem::path state_dir = canonical_root_ / ".ymh";
    std::filesystem::create_directories(state_dir, error);
    if (error) {
        std::fprintf(stderr, "ymh --host: startup rejected: cannot create state dir %s: %s\n",
                     state_dir.c_str(), error.message().c_str());
        return HostExitCode::StartupRejected;
    }
    ::chmod(state_dir.c_str(), S_IRWXU);
    write_self_ignoring_gitignore(state_dir);

    ::signal(SIGPIPE, SIG_IGN);

    // 92-D3: raise RLIMIT_CORE before the first thread or runtime object.
    // Non-fatal: a failure never blocks daemon readiness.
    if (!config_.foreground) {
        (void)apply_core_dump_policy(config_.config.logging.core_dumps,
                                     canonical_root_, stderr);
    }

    boot_id_ = config_.boot_id.value_or(HostBootId{generate_uuid_v4()});
    pid_     = host_pid();

    executor_ = std::make_unique<AsioExecutor>(io_);

    std::error_code store_error;
    db_preexisted_ =
        (std::filesystem::is_directory(canonical_root_ / ".ymh" / "sessions", store_error) &&
         !store_error) ||
        (std::filesystem::exists(canonical_root_ / ".ymh" / "sessions.db", store_error) &&
         !store_error);
    error.clear();

    try {
        registry_ = WorkspaceRegistry::open(config_.registry);
        registry_->resolvePendingMutations();
    } catch (const std::exception& registry_error) {
        std::fprintf(stderr, "ymh --host: registry open failed: %s\n", registry_error.what());
        return HostExitCode::RegistryFailed;
    }

    if (!ensureWorkspaceRegistered()) {
        std::fprintf(stderr, "ymh --host: workspace registration failed\n");
        return HostExitCode::RegistryFailed;
    }
    // The project UUID is the daemon identity now. If the caller used an
    // unrelated --workspace placeholder, the registry may have resolved the
    // canonical root to a different id; rebind the default runtime socket to
    // the actual project so discovery/liveness agree.
    if (socket_was_default) {
        try {
            config_.socket_path = local_host_socket_path(config_.workspace.value);
        } catch (const std::exception& socket_error) {
            std::fprintf(stderr, "ymh --host: cannot resolve socket path: %s\n",
                         socket_error.what());
            return HostExitCode::StartupRejected;
        }
    }

    // 46-D2.3 / NEW-4: resolve the workspace id before building the runtime;
    // `ensureWorkspaceRegistered` may have matched by id without a row at this
    // canonical path, so the optional must be guarded.
    const std::optional<WorkspaceRecord> record =
        registry_->findByCanonicalPath(canonical_root_);
    if (!record.has_value()) {
        std::fprintf(stderr, "ymh --host: workspace id is not registered at this path\n");
        return HostExitCode::RegistryFailed;
    }
    grant_store_ = open_file_grant_store(canonical_root_ / ".ymh" / "permissions.jsonc",
                                         record->id.value);
    if (config_.store_factory == nullptr) {
        try {
            project_ = resolve_project(canonical_root_, record->displayTitle);
        } catch (const std::exception& project_error) {
            std::fprintf(stderr, "ymh --host: project store setup failed: %s\n",
                         project_error.what());
            return HostExitCode::StartupRejected;
        }
    }

    WorkspaceRuntimeOptions runtime_options;
    runtime_options.config                = config_.config;
    runtime_options.root                  = canonical_root_;
    runtime_options.launch_dir            = saved_cwd_;
    runtime_options.boot_id               = to_boot_id(boot_id_);
    runtime_options.build                 = YMH_VERSION;
    runtime_options.config_digest         = config_.config_digest;
    runtime_options.config_path           = config_.config_path;
    runtime_options.attach_permission_gate = false;
    runtime_options.attach_permission_resolver = true;
    runtime_options.store_factory         = config_.store_factory;
    runtime_options.use_global_session_store = config_.store_factory == nullptr;
    runtime_options.project_id = project_.has_value()
                                     ? std::optional<ProjectId>{project_->id}
                                     : std::nullopt;
    runtime_options.provider_factory      = config_.provider_factory;
    runtime_options.executor              = executor_.get();
    runtime_options.grant_store           = grant_store_.get();

    std::expected<std::unique_ptr<WorkspaceRuntime>, WorkspaceRuntimeError> created =
        WorkspaceRuntime::create(std::move(runtime_options));
    if (!created.has_value()) {
        std::fprintf(stderr, "ymh --host: runtime setup failed (%s): %s\n",
                     runtime_error_name(created.error().code), created.error().detail.c_str());
        return mapRuntimeError(created.error().code);
    }
    runtime_ = std::move(*created);

    if (!runtime_->has_provider()) {
        std::fprintf(stderr,
                     "ymh --host: startup rejected: no LLM provider is configured "
                     "(provider setup failed)\n");
        return HostExitCode::StartupRejected;
    }

    permission_adapter_ = std::make_unique<TransportServerAdapter>();
    const std::size_t workers =
        config_.caps.max_llm_concurrency == 0 ? 1 : config_.caps.max_llm_concurrency;
    turns_ = std::make_unique<TurnExecutor>(workers, workers);
    broker_ = std::make_unique<PermissionBroker>(
        runtime_->policy(), *permission_adapter_, to_permission_config(config_.config),
        Clock::now,
        [this](const std::filesystem::path& dir) { return runtime_->add_workspace_root(dir); });
    runtime_->agents().set_permission_resolver(
        [this](const PermissionRequest& request, CancellationToken token) -> PermissionOutcome {
            std::future<PermissionOutcome> outcome = broker_->resolve(request, token);
            if (!outcome.valid()) {
                return PermissionOutcome{payload::PermissionDecisionKind::Deny, "no-resolver"};
            }
            return outcome.get();
        });
    // A persisted watch must resume its session with the resolver captured by
    // the new agent; do it only after the broker wiring above. The immediate
    // first tick is deferred until the transport/host is ready below.
    HostIdentity identity;
    identity.workspace   = config_.workspace;
    identity.boot_id     = boot_id_;
    identity.pid         = pid_;
    identity.socket_path = config_.socket_path;

    host_runtime_ = std::make_unique<HostRuntime>(
        *runtime_, *registry_, identity, *turns_, *broker_,
        [this](const EventRecord& record) { forwardEvent(record); },
        [this](const Event& event) { forwardLiveEvent(event); },
        [this](const SessionId& session, std::string detail) {
            forwardHandoffNotice(session, std::move(detail));
        });
    host_runtime_->setShutdownHook(
        [this](ShutdownReason reason) { requestShutdown(reason); });
    // `notify` is published on the agent's thread. Marshal the attention notice
    // onto the io thread before ProtocolServer fans it out; the server spools it
    // when no Interactive client is attached yet (a daemon restart resumes
    // watched monitors before the TUI connects).
    host_runtime_->setNotificationForwarder(
        [this](const SessionId& session, std::string detail) {
            forwardNotification(session, std::move(detail));
        });

    if (project_.has_value()) {
        checkpoints_ = std::make_unique<CheckpointStore>(
            canonical_root_, project_dir(project_->id) / "checkpoints");
    } else {
        checkpoints_ = std::make_unique<CheckpointStore>(canonical_root_);
    }
    std::set<SessionId> live_sessions;
    for (const SessionHeader& header : runtime_->store().list()) {
        live_sessions.insert(header.id);
    }
    checkpoints_->sweep(live_sessions, std::chrono::system_clock::now());
    runtime_->tools().set_checkpoint_recorder(checkpoints_.get());
    host_runtime_->set_checkpoint_store(checkpoints_.get());

    protocol::ProtocolServerConfig server_config;
    server_config.uid           = protocol::current_uid();
    server_config.workspace     = protocol::WorkspaceId{config_.workspace.value};
    server_config.boot_id       = to_protocol_boot_id(boot_id_);
    server_config.pid           = pid_;
    server_config.build         = YMH_VERSION;
    server_config.config_digest = config_.config_digest;
    server_config.active_turns  = [this] {
        return turns_ != nullptr ? turns_->inFlight() : std::size_t{0};
    };
    server_config.refresh_permissions = [this] { (void)runtime_->reload_permissions(); };
    protocol_ = std::make_unique<ProtocolServer>(*host_runtime_, server_config);
    host_runtime_->attachServer(*protocol_);
    protocol_->set_owner_liveness_sink(
        [this](std::size_t live, std::chrono::steady_clock::time_point last) {
            live_owner_count_.store(live);
            last_owner_frame_mono_.store(last);
        });
    host_runtime_->setOwnerSnapshotSource([this] { return ownerSnapshot(); });

    transport_ = std::make_unique<TransportServer>(*protocol_, config_.socket_path.string(),
                                                   io_);
    transport_->setRunnerStartHook(
        [this] { executor_->bindRunnerThread(std::this_thread::get_id()); });
    // The subscribe catch-up yields one batch per post; without this the replay
    // runs to completion on the io thread and a large resume monopolizes it.
    protocol_->setPost([this](std::function<void()> fn) {
        if (transport_ != nullptr) {
            (void)transport_->post(std::move(fn));
        }
    });
    permission_adapter_->attach(*protocol_, *transport_);

    signals_ = std::make_unique<asio::signal_set>(transport_->io(), SIGTERM, SIGINT, SIGHUP);
    heartbeat_timer_ = std::make_unique<asio::steady_timer>(transport_->io());
    lease_timer_     = std::make_unique<asio::steady_timer>(transport_->io());

    try {
        transport_->start(protocol::HostBootId{
            config_.predecessor_boot_id.has_value() ? config_.predecessor_boot_id->value
                                                    : std::string{}});
    } catch (const protocol::TransportError& transport_error) {
        return mapTransportError(transport_error.code());
    } catch (const std::exception&) {
        return HostExitCode::SocketBindFailed;
    }

    struct stat socket_status {};
    if (::lstat(config_.socket_path.c_str(), &socket_status) == 0) {
        own_socket_inode_ = socket_status.st_ino;
    }

    // The host, transport, and permission resolver are ready: reopen watched
    // monitors and fire their first check promptly.
    runtime_->resume_watches();

    claim_.workspace   = config_.workspace;
    claim_.pid         = pid_;
    claim_.bootId      = boot_id_;
    claim_.socketPath  = config_.socket_path;
    try {
        registry_->claimHost(claim_);
    } catch (const std::exception& claim_error) {
        std::fprintf(stderr, "ymh --host: claimHost failed: %s\n", claim_error.what());
        return HostExitCode::RegistryFailed;
    }

    // 23 §7 (SL-I19/SL-I20): repair a junction whose session erase committed but
    // whose junction removal was lost to a crash. Runs only in this flock-held
    // startup window (between claimHost and Serving) and only when the session
    // store pre-existed the writable open -- a freshly created empty store would
    // otherwise classify every junction as an orphan.
    if (db_preexisted_ && runtime_->persistence() != nullptr) {
        for (const WorkspaceSessionRecord& junction : registry_->listSessions(config_.workspace)) {
            if (!runtime_->persistence()->load(junction.sessionId).has_value()) {
                try {
                    registry_->removeSession(config_.workspace, junction.sessionId);
                } catch (const std::exception& sweep_error) {
                    std::fprintf(stderr, "ymh --host: orphan sweep failed: %s\n",
                                 sweep_error.what());
                }
            }
        }
    }

    armSignals();
    armHeartbeat();
    armLeaseRenewal();
    armOwnerWatchdog();

    host_runtime_->setState(protocol::HostState::Serving);
    state_.store(protocol::HostState::Serving);
    return HostExitCode::Ok;
}

HostExitCode WorkspaceHost::Impl::serve() {
    std::unique_lock<std::mutex> lock(shutdown_mutex_);
    shutdown_cv_.wait(lock, [this] { return shutdown_requested_; });
    lock.unlock();
    return coordinator();
}

HostExitCode WorkspaceHost::Impl::coordinator() {
    state_.store(protocol::HostState::Draining);
    if (host_runtime_ != nullptr) {
        host_runtime_->setState(protocol::HostState::Draining);
    }

    // 24-D3 §4 (amends 16 §4.3): finalize before join. Flush client outbound
    // queues, then cancel every in-flight turn + park + close each resident
    // session, then deny pending permissions so no worker is left blocked on
    // the broker. Only then join (AL13): a worker waiting on a permission
    // future must be woken first or the join deadlocks.
    if (protocol_ != nullptr) {
        protocol_->waitForDrain(config_.shutdown_grace);
    }
    if (runtime_ != nullptr) {
        runtime_->agents().finalizeAll();
    }
    if (broker_ != nullptr) {
        broker_->denyAll("shutdown");
    }

    if (turns_ != nullptr) {
        const TurnExecutor::DrainResult result = turns_->drain(config_.shutdown_grace);
        if (result == TurnExecutor::DrainResult::TimedOut) {
            // AL11: a worker could not be joined within the grace. Destructors
            // must not run over live worker state; best-effort socket unlink
            // then hard-exit, matching 16 §5.1's watchdog.
            unlinkSocketIfOwned();
            std::_Exit(static_cast<int>(HostExitCode::Internal));
        }
    }

    // Quiesced: the ordered teardown below is now destructor-safe. Children
    // (PTY sessions, MCP servers) are torn down before the transport socket
    // stops so none outlives it (24-D9/AL28).
    if (runtime_ != nullptr) {
        runtime_->shutdownChildren(config_.shutdown_grace);
    }

    // 16 §4.3 step 7 (N2-L3/N3-M1): stop and UNCONDITIONALLY join the watchdog
    // before TransportServer::stop(); the stop/join handshake, not a timeout,
    // bounds the wait, so steps 8-9 still run on the orphan path.
    requestWatchdogStop();
    if (watchdog_thread_.joinable()) {
        watchdog_thread_.join();
    }

    cancelTimersAndSignals();
    if (transport_ != nullptr) {
        transport_->stop();
    }

    if (runtime_ != nullptr) {
        if (SessionPersistence* persistence = runtime_->persistence(); persistence != nullptr) {
            try {
                persistence->close();
            } catch (const std::exception&) {
            }
        }
    }

    if (registry_ != nullptr) {
        try {
            registry_->releaseHost(config_.workspace, boot_id_);
        } catch (const std::exception&) {
        }
    }

    unlinkSocketIfOwned();

    state_.store(protocol::HostState::Stopped);
    if (host_runtime_ != nullptr) {
        host_runtime_->setState(protocol::HostState::Stopped);
    }
    return HostExitCode::Ok;
}

void WorkspaceHost::Impl::cleanupStartupFailure() {
    cancelTimersAndSignals();
    if (transport_ != nullptr) {
        try {
            transport_->stop();
        } catch (const std::exception&) {
        }
    }
    if (runtime_ != nullptr) {
        if (SessionPersistence* persistence = runtime_->persistence(); persistence != nullptr) {
            try {
                persistence->close();
            } catch (const std::exception&) {
            }
        }
    }
    if (registry_ != nullptr && !boot_id_.value.empty()) {
        try {
            registry_->releaseHost(config_.workspace, boot_id_);
        } catch (const std::exception&) {
        }
    }

    signals_.reset();
    heartbeat_timer_.reset();
    lease_timer_.reset();
    transport_.reset();
    protocol_.reset();
    host_runtime_.reset();
    broker_.reset();
    // 24-D3/AL10: ~TurnExecutor hard-exits on a non-quiesced state, so every
    // teardown path must drain first. Startup never submitted a body, so this
    // joins the idle workers immediately.
    if (turns_ != nullptr) {
        (void)turns_->drain(config_.shutdown_grace);
    }
    turns_.reset();
    permission_adapter_.reset();
    registry_.reset();
    runtime_.reset();
}

void WorkspaceHost::Impl::restoreCwd() {
    if (chdir_done_ && config_.foreground && !saved_cwd_.empty()) {
        std::error_code error;
        std::filesystem::current_path(saved_cwd_, error);
    }
    chdir_done_ = false;
}

void WorkspaceHost::Impl::forwardEvent(const EventRecord& record) {
    if (transport_ != nullptr && transport_->running()) {
        transport_->post([this, record] {
            if (protocol_ != nullptr) {
                protocol_->onEventCommitted(record);
            }
        });
    }
}

void WorkspaceHost::Impl::forwardLiveEvent(const Event& event) {
    if (transport_ != nullptr && transport_->running()) {
        transport_->post([this, event] {
            if (protocol_ != nullptr) {
                protocol_->onLiveEvent(event);
            }
        });
    }
}

void WorkspaceHost::Impl::forwardNotification(const SessionId& session, std::string detail) {
    if (transport_ != nullptr && transport_->running()) {
        transport_->post([this, session, detail = std::move(detail)]() mutable {
            if (protocol_ != nullptr) {
                protocol_->onNotification(session, std::move(detail));
            }
        });
    }
}

void WorkspaceHost::Impl::forwardHandoffNotice(const SessionId& session, std::string detail) {
    if (transport_ != nullptr && transport_->running()) {
        transport_->post([this, session, detail = std::move(detail)]() mutable {
            if (protocol_ != nullptr) {
                protocol_->onHandoffResult(session, std::move(detail));
            }
        });
    }
}

void WorkspaceHost::Impl::armSignals() {
    if (signals_ == nullptr) {
        return;
    }
    signals_->async_wait([this](const std::error_code& error, int signal_number) {
        if (error) {
            return;
        }
        if (signal_number == SIGTERM || signal_number == SIGINT) {
            requestShutdown(ShutdownReason::Signal);
            return;
        }
        armSignals();
    });
}

void WorkspaceHost::Impl::armHeartbeat() {
    if (heartbeat_timer_ == nullptr || registry_ == nullptr) {
        return;
    }
    heartbeat_timer_->expires_after(config_.heartbeat_interval);
    heartbeat_timer_->async_wait([this](const std::error_code& error) {
        if (error) {
            return;
        }
        try {
            registry_->heartbeat(claim_);
        } catch (const std::exception&) {
        }
        armHeartbeat();
    });
}

void WorkspaceHost::Impl::armLeaseRenewal() {
    if (lease_timer_ == nullptr || runtime_ == nullptr) {
        return;
    }
    lease_timer_->expires_after(config_.persistence.renew_interval);
    lease_timer_->async_wait([this](const std::error_code& error) {
        if (error) {
            return;
        }
        try {
            runtime_->renewLeases();
        } catch (const std::exception&) {
        }
        armLeaseRenewal();
    });
}

void WorkspaceHost::Impl::armOwnerWatchdog() {
    if (!owner_watchdog_armed(config_) || watchdog_thread_.joinable()) {
        return;
    }
    watchdog_stop_.store(false);
    watchdog_thread_ = std::thread([this] { ownerWatchdogLoop(); });
}

void WorkspaceHost::Impl::requestWatchdogStop() noexcept {
    watchdog_stop_.store(true);
    watchdog_cv_.notify_all();
}

void WorkspaceHost::Impl::publishOwnerSnapshot(
    std::shared_ptr<const std::vector<SupervisorId>> snapshot) {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    fresh_owner_snapshot_ = std::move(snapshot);
}

std::shared_ptr<const std::vector<SupervisorId>> WorkspaceHost::Impl::ownerSnapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    return fresh_owner_snapshot_;
}

void WorkspaceHost::Impl::ownerWatchdogLoop() {
    set_current_thread_name("ymh-watchdog");
    const std::chrono::milliseconds idle_timeout = protocol::TransportLimits{}.idle_timeout;
    // 16 §5.1 (R4-L4): the whole-teardown bound = 3 * shutdown_grace (session
    // drain/close, waitForDrain, TurnExecutor::drain) + 2 * watchdog_interval
    // (join handshake + one tick margin) = 34 s at the defaults.
    const std::chrono::milliseconds teardown_budget =
        3 * config_.shutdown_grace + 2 * config_.watchdog_interval;

    std::unique_lock<std::mutex> lock(watchdog_mutex_);
    while (true) {
        watchdog_cv_.wait_for(lock, config_.watchdog_interval);
        if (watchdog_stop_.load()) {
            return;
        }
        try {
            const std::chrono::steady_clock::time_point m = config_.owner_monotonic_clock();
            const std::int64_t w = epoch_ms(config_.owner_wall_clock());
            const bool live = live_owner_count_.load() > 0 &&
                              (m - last_owner_frame_mono_.load()) <= idle_timeout;

            std::vector<SupervisorId> ids;
            for (const SupervisorRow& row : registry_->listSupervisors()) {
                if (isFresh(row, w, config_.owner_lease_ttl)) {
                    ids.push_back(row.id);
                }
            }
            const bool fresh = !ids.empty();
            publishOwnerSnapshot(
                std::make_shared<const std::vector<SupervisorId>>(std::move(ids)));
            // A registered watch is a persistent owner interest: the monitored
            // workspace must stay alive while the user works in another
            // project (or the TUI is detached). Explicit host.shutdown/SIGTERM
            // still stops it.
            const bool watched = runtime_ != nullptr && runtime_->has_watches();

            if (live || fresh || watched) {
                ownerless_since_.reset();
                escalation_armed_.store(false);
                continue;
            }
            if (!ownerless_since_.has_value()) {
                ownerless_since_ = m;
            }
            if (!escalation_armed_.load() &&
                (m - *ownerless_since_) >= config_.owner_grace) {
                escalation_armed_.store(true);
                escalation_deadline_ = m + teardown_budget;
                requestShutdown(ShutdownReason::NoOwners);
                continue;
            }
            if (escalation_armed_.load() && m >= escalation_deadline_) {
                std::_Exit(static_cast<int>(HostExitCode::Internal));
            }
        } catch (...) {
            // 16 §5.1 (O-M2): publish an EMPTY snapshot (fail-safe toward
            // termination) and keep the thread alive; an escaping exception
            // must never remove orphan prevention.
            publishOwnerSnapshot(std::make_shared<const std::vector<SupervisorId>>());
            continue;
        }
    }
}

void WorkspaceHost::Impl::cancelTimersAndSignals() {
    if (signals_ != nullptr) {
        signals_->cancel();
    }
    if (heartbeat_timer_ != nullptr) {
        heartbeat_timer_->cancel();
    }
    if (lease_timer_ != nullptr) {
        lease_timer_->cancel();
    }
}

void WorkspaceHost::Impl::unlinkSocketIfOwned() {
    if (!own_socket_inode_.has_value()) {
        return;
    }
    struct stat status {};
    if (::lstat(config_.socket_path.c_str(), &status) == 0 && status.st_ino == *own_socket_inode_) {
        ::unlink(config_.socket_path.c_str());
    }
    own_socket_inode_.reset();
}

WorkspaceHost::WorkspaceHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

WorkspaceHost::~WorkspaceHost() = default;

std::unique_ptr<WorkspaceHost> WorkspaceHost::create(HostConfig config) {
    std::error_code error;
    if (!std::filesystem::is_directory(config.workspace_root, error)) {
        throw HostError(protocol::HostErrorCode::WorkspaceMissing,
                        "workspace root is not a directory: " + config.workspace_root.string());
    }
    return std::unique_ptr<WorkspaceHost>(
        new WorkspaceHost(std::make_unique<Impl>(std::move(config))));
}

HostExitCode WorkspaceHost::run() { return impl_->run(); }

void WorkspaceHost::requestShutdown(ShutdownReason reason) noexcept {
    impl_->requestShutdown(reason);
}

protocol::HostState WorkspaceHost::state() const noexcept { return impl_->state(); }
WorkspaceId         WorkspaceHost::workspace() const noexcept { return impl_->workspace(); }
HostBootId          WorkspaceHost::bootId() const noexcept { return impl_->bootId(); }
HostPid             WorkspaceHost::pid() const noexcept { return impl_->pid(); }
const std::filesystem::path& WorkspaceHost::socketPath() const noexcept {
    return impl_->socketPath();
}

SessionManager&       WorkspaceHost::sessions() { return impl_->sessions(); }
WorkspaceRegistry&    WorkspaceHost::registry() { return impl_->registry(); }
SessionStore&         WorkspaceHost::store() { return impl_->store(); }
ExecutionEnvironment& WorkspaceHost::environment() { return impl_->environment(); }
ResourceGovernor&     WorkspaceHost::caps() { return impl_->caps(); }

std::size_t WorkspaceHost::attachedClients() const noexcept { return impl_->attachedClients(); }

bool WorkspaceHost::ownerless() const noexcept { return impl_->ownerless(); }

std::shared_ptr<const std::vector<SupervisorId>> WorkspaceHost::freshOwnerSnapshot() const {
    return impl_->freshOwnerSnapshot();
}

void WorkspaceHost::activateSession(SessionId session) {
    impl_->activateSession(std::move(session));
}
void WorkspaceHost::suspendSession(SessionId session) noexcept {
    impl_->suspendSession(std::move(session));
}
std::optional<SessionId> WorkspaceHost::activeSession() const noexcept {
    return impl_->activeSession();
}

protocol::ClientId WorkspaceHost::onClientAttached(protocol::ClientId id) {
    return impl_->onClientAttached(id);
}
void WorkspaceHost::onClientDetached(protocol::ClientId id) noexcept {
    impl_->onClientDetached(id);
}

std::vector<std::string> ForkExecLauncher::build_argv(
    const HostConfig& config, const std::filesystem::path& executable) {
    std::vector<std::string> argv;
    argv.push_back(executable.string());
    argv.push_back("--host");
    argv.push_back("--workspace");
    argv.push_back(config.workspace.value);
    argv.push_back("--root");
    argv.push_back(config.workspace_root.string());
    argv.push_back("--socket");
    argv.push_back(config.socket_path.string());
    if (!config.config_path.empty()) {
        argv.push_back("--config");
        argv.push_back(config.config_path.string());
    }
    if (!config.config_digest.empty()) {
        argv.push_back("--config-digest");
        argv.push_back(config.config_digest);
    }
    if (config.boot_id.has_value()) {
        argv.push_back("--boot-id");
        argv.push_back(config.boot_id->value);
    }
    if (config.predecessor_boot_id.has_value()) {
        argv.push_back("--predecessor-boot-id");
        argv.push_back(config.predecessor_boot_id->value);
    }
    return argv;
}

HostLauncher::SpawnResult ForkExecLauncher::spawn(const HostConfig& config) {
    std::filesystem::path executable = executable_;
    if (executable.empty()) {
        std::error_code error;
        executable = std::filesystem::read_symlink("/proc/self/exe", error);
        if (error) {
            throw HostError(protocol::HostErrorCode::SocketUnavailable,
                            "cannot resolve /proc/self/exe");
        }
    }
    if (executable.is_relative()) {
        executable = std::filesystem::absolute(executable);
    }

    std::error_code error;
    std::filesystem::create_directories(config.workspace_root / ".ymh", error);
    write_self_ignoring_gitignore(config.workspace_root / ".ymh");

    const HostBootId boot_id = config.boot_id.value_or(HostBootId{generate_uuid_v4()});
    HostConfig       effective = config;
    effective.boot_id          = boot_id;
    const std::vector<std::string> argv_strings = build_argv(effective, executable);

    int diagnostic_pipe[2] = {-1, -1};
    if (::pipe2(diagnostic_pipe, O_CLOEXEC) != 0) {
        diagnostic_pipe[0] = -1;
        diagnostic_pipe[1] = -1;
    }

    const pid_t child = ::fork();
    if (child < 0) {
        if (diagnostic_pipe[0] >= 0) {
            ::close(diagnostic_pipe[0]);
        }
        if (diagnostic_pipe[1] >= 0) {
            ::close(diagnostic_pipe[1]);
        }
        throw HostError(protocol::HostErrorCode::SocketUnavailable, "fork failed");
    }
    if (child == 0) {
        const int diagnostic_fd = diagnostic_pipe[1];
        if (diagnostic_pipe[0] >= 0) {
            ::close(diagnostic_pipe[0]);
        }
        ::setsid();
        ::umask(0077);

        const int log_fd =
            ::open(config.log_sink.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (log_fd < 0) {
            char      message[768];
            const int saved = errno;
            std::snprintf(message, sizeof message, "cannot open log sink %s: %s",
                          config.log_sink.c_str(), std::strerror(saved));
            write_child_diagnostic(diagnostic_fd, message);
            ::_exit(static_cast<int>(HostExitCode::StartupRejected));
        }
        ::dup2(log_fd, STDOUT_FILENO);
        ::dup2(log_fd, STDERR_FILENO);
        const int dev_null = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (dev_null >= 0) {
            ::dup2(dev_null, STDIN_FILENO);
            if (dev_null > STDERR_FILENO) {
                ::close(dev_null);
            }
        }
        if (log_fd > STDERR_FILENO) {
            ::close(log_fd);
        }
        close_extra_fds(diagnostic_fd);

        std::vector<char*> argv;
        argv.reserve(argv_strings.size() + 1);
        for (const std::string& argument : argv_strings) {
            argv.push_back(const_cast<char*>(argument.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(executable.c_str(), argv.data());
        char      message[1024];
        const int saved = errno;
        if (saved == ENOENT && executable.is_absolute()) {
            std::snprintf(message, sizeof message,
                          "execve failed: %s (%s) (a missing shared library or interpreter "
                          "can cause this: run 'ldd %s')",
                          std::strerror(saved), executable.c_str(), executable.c_str());
        } else {
            std::snprintf(message, sizeof message, "execve failed: %s (%s)",
                          std::strerror(saved), executable.c_str());
        }
        write_child_diagnostic(diagnostic_fd, message);
        ::_exit(static_cast<int>(HostExitCode::StartupRejected));
    }

    if (diagnostic_pipe[1] >= 0) {
        ::close(diagnostic_pipe[1]);
    }
    if (diagnostic_pipe[0] >= 0) {
        ::fcntl(diagnostic_pipe[0], F_SETFL, O_NONBLOCK);
    }
    return SpawnResult{HostPid{static_cast<std::int32_t>(child)}, boot_id, config.socket_path,
                       diagnostic_pipe[0]};
}

void ForkExecLauncher::requestStop(HostPid pid, ShutdownReason) {
    if (pid > 0) {
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
}

bool ForkExecLauncher::isAlive(HostPid pid) const {
    if (pid <= 0) {
        return false;
    }
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }
    return errno != ESRCH;
}

std::optional<int> ForkExecLauncher::tryReap(HostPid pid) {
    if (pid <= 0) {
        return std::nullopt;
    }
    int         status = 0;
    const pid_t result = ::waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
    if (result <= 0) {
        return std::nullopt;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

std::string HostLifecycle::config_digest(const WorkspaceRecord& record) const {
    const std::filesystem::path global =
        config_path_.empty() ? default_global_config_path() : config_path_;
    return config_fingerprint(global, workspace_config_path(record.canonicalPath));
}

HostConfig HostLifecycle::configFor(const WorkspaceRecord& record) const {
    HostConfig config;
    config.workspace      = record.id;
    config.workspace_root = record.canonicalPath;
    config.socket_path    = local_host_socket_path(record.id.value);
    config.log_sink       = workspace_log_path(record.canonicalPath);
    std::error_code path_error;
    const std::filesystem::path global =
        config_path_.empty() ? default_global_config_path() : config_path_;
    const std::filesystem::path absolute = std::filesystem::weakly_canonical(global, path_error);
    config.config_path    = path_error ? global : absolute;
    config.config_digest  = config_digest(record);
    config.registry       = default_registry_config();
    config.persistence.db_path   = record.canonicalPath / ".ymh" / "sessions.db";
    config.persistence.lock_path = workspace_lock_path(record.canonicalPath);
    config.require_owner         = true;
    config.watchdog_disabled     = false;
    // 87-D1/87-I3: the claim being replaced (captured pre-reap by `ensureRunning`,
    // which copies the record before `reapIfStale`). Empty only on the no-claim
    // path where `record.host` is absent.
    if (record.host.has_value()) {
        config.predecessor_boot_id = record.host->bootId;
    }
    return config;
}

ReapResult HostLifecycle::reapIfStale(const WorkspaceRecord& record) {
    if (!record.host.has_value()) {
        return ReapResult::Absent;
    }
    if (registry_.probeLiveness(record.id) == HostLiveness::Live) {
        return ReapResult::Live;
    }
    return registry_.reapHost(record.id) ? ReapResult::Reaped : ReapResult::Absent;
}

AttachResult HostLifecycle::spawnAndAttach(const WorkspaceRecord& record,
                                           const AttachIdentity&  identity,
                                           const AttachBudget&    budget,
                                           std::chrono::steady_clock::time_point deadline,
                                           const std::string&     config_digest) {
    HostConfig                          config  = configFor(record);
    config.config_digest = config_digest;
    const HostLauncher::SpawnResult     spawned = launcher_.spawn(config);
    // 69-D5: the diagnostic pipe read end is parent-owned and single-consumer;
    // this closer releases it on every return/throw path (success, winner
    // attach, and both failure paths).
    struct DiagnosticFdCloser {
        int fd;
        ~DiagnosticFdCloser() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    } close_diagnostic{spawned.diagnostic_fd};
    const std::chrono::steady_clock::time_point readiness_deadline =
        std::chrono::steady_clock::now() + std::min(budget.spawn_readiness, remaining_until(deadline));
    std::optional<int> daemon_exit;
    std::string        last_error;
    std::string        phase = "spawn readiness";
    while (std::chrono::steady_clock::now() < readiness_deadline) {
        // A zombie satisfies `isAlive` (kill(pid,0) succeeds), so reap first: an
        // exited daemon is authoritative and must end the wait at once instead
        // of spinning the whole budget into a misleading "not yet published".
        if (const std::optional<int> status = launcher_.tryReap(spawned.pid);
            status.has_value()) {
            daemon_exit = status;
            last_error =
                startup_failure_reason(*status, spawned.diagnostic_fd, config.log_sink);
            break;
        }
        // Ordering invariant: the daemon binds its socket before publishing its
        // claim, so a published claim implies the socket is bound. Gate readiness
        // on the claim and connect second; the retry loop covers a socket that is
        // bound but not yet accepting.
        const std::optional<WorkspaceRecord> current = registry_.findById(record.id);
        if (current.has_value() && current->host.has_value()) {
            // D-F1: a claim whose boot nonce is not ours means a concurrent
            // supervisor's daemon won the workspace flock and ours is exiting.
            // Retrying our own nonce can never succeed, so hand off to the
            // winner-attach path immediately instead of burning the budget.
            if (current->host->bootId.value != spawned.bootId.value) {
                last_error = "another daemon owns the workspace";
                break;
            }
            try {
                return AttachResult{connect_checked(spawned.socketPath, record.id,
                                                    spawned.bootId, identity, budget, deadline,
                                                    config_digest),
                                    true, {}};
            } catch (const std::exception& error) {
                last_error = error.what();
            }
        } else {
            last_error = "host claim not yet published";
        }
        if (!launcher_.isAlive(spawned.pid)) {
            last_error = "daemon exited before publishing its claim";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    if (!daemon_exit.has_value()) {
        launcher_.requestStop(spawned.pid, ShutdownReason::StartupFailure);
    }

    // D-F1 spawn race: another supervisor may have won the workspace flock and
    // our daemon exited `WorkspaceBusy`. Attach to the winner instead of
    // failing; never signal it. Any other exit is not a race, so fail fast.
    const bool race_possible =
        !daemon_exit.has_value() ||
        *daemon_exit == static_cast<int>(HostExitCode::WorkspaceBusy);
    phase = "winner attach";
    const std::chrono::steady_clock::time_point winner_deadline =
        std::chrono::steady_clock::now() + std::min(budget.winner, remaining_until(deadline));
    while (race_possible && std::chrono::steady_clock::now() < winner_deadline) {
        const std::optional<WorkspaceRecord> current = registry_.findById(record.id);
        if (current.has_value() && current->host.has_value()) {
            try {
                return AttachResult{connect_checked(current->host->socketPath, current->id,
                                                    current->host->bootId, identity, budget,
                                                    deadline, config_digest),
                                    false, {}};
            } catch (const std::exception& error) {
                last_error = error.what();
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    if (std::chrono::steady_clock::now() >= deadline) {
        throw HostError(protocol::HostErrorCode::HostUnreachable,
                        "startup exceeded " + std::to_string(budget.total.count()) +
                            " ms during " + phase + ": " + last_error);
    }
    throw HostError(protocol::HostErrorCode::HostUnreachable,
                    "daemon did not become ready: " + last_error);
}

LiveProbe HostLifecycle::probeLive(const WorkspaceRecord& record,
                                   const AttachIdentity&  identity,
                                   const AttachBudget&    budget,
                                   std::chrono::steady_clock::time_point deadline,
                                   const std::string&     config_digest) {
    LiveProbe probe;
    const WorkspaceLockProbe lock = probeWorkspaceLock(record.canonicalPath);
    probe.holder_pid = lock.pid;
    if (!lock.held) {
        probe.outcome = LiveProbeOutcome::NoHolder;
        return probe;
    }
    try {
        probe.connection = connect_checked(record.host->socketPath, record.id,
                                           record.host->bootId, identity, budget, deadline,
                                           config_digest);
        probe.outcome = LiveProbeOutcome::Attached;
        return probe;
    } catch (const HostError& error) {
        if (error.code() == protocol::HostErrorCode::AttachRejected) {
            probe.outcome = LiveProbeOutcome::IdentityMismatch;
            return probe;
        }
        throw;
    } catch (const std::exception&) {
        // Bounded connect/handshake failure: classify the holder below.
    }
    // 76-D5: the lock diagnostic is a hint, never an authorization to kill. A
    // boot-id match with a not-provably-dead holder is our wedged daemon;
    // otherwise the holder is foreign. `Unknown` is not proven dead.
    const bool boot_matches = lock.bootId.has_value() &&
                              lock.bootId.value() == record.host->bootId.value;
    if (boot_matches && killHint(lock.pid.value_or(0)) != KillHint::Dead) {
        probe.outcome = LiveProbeOutcome::OurDaemonUnresponsive;
    } else {
        probe.outcome = LiveProbeOutcome::ForeignLockHolder;
    }
    return probe;
}

AttachResult HostLifecycle::ensureRunning(WorkspaceId workspace, AttachIdentity identity,
                                          const AttachBudget& budget) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + budget.total;
    const std::optional<WorkspaceRecord> record = registry_.findById(workspace);
    if (!record.has_value()) {
        throw HostError(protocol::HostErrorCode::WorkspaceMissing,
                        "no workspace row for id " + workspace.value);
    }
    const std::string digest = config_digest(*record);
    const auto identity_note = [&](AttachResult result) -> AttachResult {
        if (result.connection == nullptr) {
            return result;
        }
        const protocol::HelloIdentityMismatch mismatch =
            protocol::classify_hello_identity(result.connection->hello(), YMH_VERSION, digest);
        if (mismatch.build || mismatch.config) {
            const std::string build = result.connection->hello().server_build.empty()
                                          ? std::string{"unknown"}
                                          : result.connection->hello().server_build;
            result.notice = mismatch.server_older
                                ? "daemon identity is still " + build +
                                      "; run `ymh workspace restart` to replace it"
                                : "daemon is newer than this client; using " + build;
        }
        return result;
    };
    if (record->host.has_value() &&
        registry_.probeLiveness(workspace) == HostLiveness::Remote) {
        throw HostError(
            protocol::HostErrorCode::WorkspaceLockForeign,
            "workspace daemon is running on another host; stop it there "
            "(`ymh workspace stop <path>` on that machine)");
    }
    if (!record->host.has_value()) {
        return identity_note(spawnAndAttach(*record, identity, budget, deadline, digest));
    }
    LiveProbe probe = probeLive(*record, identity, budget, deadline, digest);
    const std::string lock_path = workspace_lock_path(record->canonicalPath).string();
    switch (probe.outcome) {
        case LiveProbeOutcome::Attached: {
            const protocol::HelloResult& hello = probe.connection->hello();
            const protocol::HelloIdentityMismatch mismatch =
                protocol::classify_hello_identity(hello, YMH_VERSION, digest);
            if (!mismatch.build && !mismatch.config) {
                return AttachResult{std::move(probe.connection), false, {}};
            }
            if (!mismatch.server_older) {
                return AttachResult{std::move(probe.connection), false,
                                    "daemon is newer than this client; using " +
                                        hello.server_build};
            }
            if (hello.active_turns > 0) {
                return AttachResult{std::move(probe.connection), false,
                                    "daemon is out of date; restart deferred: " +
                                        std::to_string(hello.active_turns) +
                                        " turn(s) in flight"};
            }
            // A newer client is the fresh owner: replace the daemon even when
            // older clients are attached. `daemon_stop` is the existing
            // administrative override; `active_turns == 0` is the safety gate.
            bool shutdown_requested = false;
            bool turns_in_flight = false;
            try {
                (void)probe.connection->request(protocol::method::kHostShutdown,
                                                {{"reason", "daemon_stop"}});
                shutdown_requested = true;
            } catch (const protocol::RpcException& error) {
                if (error.code() == protocol::code_value(protocol::AppCode::TurnsInFlight)) {
                    turns_in_flight = true;
                }
                // Automation profiles cannot call host.shutdown. Re-ask over the
                // Interactive control channel; `daemon_stop` is the
                // administrative override, and `active_turns == 0` is the gate.
            } catch (const std::exception&) {
                // Automation profiles cannot call host.shutdown. Re-ask over the
                // Interactive control channel; `daemon_stop` is the
                // administrative override, and `active_turns == 0` is the gate.
            }
            if (!shutdown_requested && !turns_in_flight) {
                try {
                    std::unique_ptr<HostConnection> control = connect_to(record->host->socketPath);
                    (void)control->request(protocol::method::kHostShutdown,
                                           {{"reason", "daemon_stop"}});
                    shutdown_requested = true;
                    control->close();
                } catch (const protocol::RpcException& error) {
                    if (error.code() ==
                        protocol::code_value(protocol::AppCode::TurnsInFlight)) {
                        turns_in_flight = true;
                    }
                } catch (const std::exception&) {
                    // The daemon may already be draining; the wait below decides.
                }
            }
            if (turns_in_flight) {
                // A turn started between hello and the shutdown request. Keep
                // using the old daemon instead of cancelling the turn.
                return AttachResult{std::move(probe.connection), false,
                                    "daemon is out of date; restart deferred: "
                                    "turn(s) in flight"};
            }
            probe.connection->close();

            const std::chrono::steady_clock::time_point release_deadline =
                std::min(deadline, std::chrono::steady_clock::now() +
                                       std::chrono::seconds{15});
            while (std::chrono::steady_clock::now() < release_deadline &&
                   registry_.probeLiveness(workspace) == HostLiveness::Live) {
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
            if (registry_.probeLiveness(workspace) == HostLiveness::Live) {
                throw HostError(
                    protocol::HostErrorCode::HostUnresponsive,
                    "the old daemon did not release the workspace within 15 s; "
                    "run `ymh workspace restart <path> --force`");
            }
            const std::optional<WorkspaceRecord> refreshed = registry_.findById(workspace);
            if (refreshed.has_value() && refreshed->host.has_value()) {
                if (registry_.probeLiveness(workspace) == HostLiveness::Remote) {
                    throw HostError(protocol::HostErrorCode::WorkspaceLockForeign,
                                    "workspace daemon moved to another host during upgrade");
                }
                (void)registry_.reapHost(workspace);
            }
            return identity_note(spawnAndAttach(*record, identity, budget, deadline, digest));
        }
        case LiveProbeOutcome::NoHolder:
            reapIfStale(*record);
            return identity_note(spawnAndAttach(*record, identity, budget, deadline, digest));
        case LiveProbeOutcome::IdentityMismatch:
            throw HostError(protocol::HostErrorCode::AttachRejected,
                            "attach identity mismatch at " +
                                record->host->socketPath.string());
        case LiveProbeOutcome::OurDaemonUnresponsive:
            throw HostError(
                protocol::HostErrorCode::HostUnresponsive,
                "host unresponsive: sidecar lock " + lock_path + " held by pid " +
                    std::to_string(probe.holder_pid.value_or(0)) + " (boot " +
                    record->host->bootId.value + ") did not answer host.hello within the probe deadline");
        case LiveProbeOutcome::ForeignLockHolder:
            throw HostError(
                protocol::HostErrorCode::WorkspaceLockForeign,
                "workspace lock " + lock_path + " is held by a process that is not this workspace's daemon (observed pid " +
                    (probe.holder_pid.has_value() ? std::to_string(*probe.holder_pid)
                                                  : std::string{"none"}) +
                    ", registry claim boot " + record->host->bootId.value + ")");
    }
    throw HostError(protocol::HostErrorCode::HostUnreachable,
                    "ensureRunning: unclassified live-probe outcome");
}

void HostLifecycle::detach(WorkspaceId, protocol::ClientId) {}

void HostLifecycle::requestGracefulStop(WorkspaceId workspace) {
    const std::optional<WorkspaceRecord> record = registry_.findById(workspace);
    if (!record.has_value() || !record->host.has_value()) {
        return;
    }
    try {
        auto connection = connect_to(record->host->socketPath);
        [[maybe_unused]] const nlohmann::json reply =
            connection->request(protocol::method::kHostShutdown, {{"reason", "supervisor stop"}});
        connection->close();
    } catch (const std::exception&) {
    }
}

} // namespace ymh
