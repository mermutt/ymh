#pragma once

// Unix-socket server layer (docs/design/05-transport.md §3.1–§3.3, §9).
//
// Wraps a `ProtocolServer` with an Asio acceptor on the per-host daemon socket.
// It owns the accept loop and the async reads/writes; it never interprets a
// frame. Every accepted connection reports its SO_PEERCRED to the protocol
// engine, which enforces the same-UID trust boundary (§4.2, T15).
//
// The `ProtocolServer` must outlive the `TransportServer`.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

#include <sys/types.h>

#include <asio.hpp>

#include "ymh/transport/protocol.hpp"
#include "ymh/transport/protocol_server.hpp"

namespace ymh::protocol {

class SocketSession;

// Startup failure of `TransportServer::start()` (04 §5.2, 11 §2.3). The code
// mirrors the `HostErrorCode` the daemon reports: `AlreadyRunning` when the
// connect-probe reaches a live server, `SocketUnavailable` for any other probe
// errno, and `SocketPathTooLong` before bind.
class TransportError : public std::runtime_error {
public:
    TransportError(HostErrorCode code, std::string message);
    [[nodiscard]] HostErrorCode code() const noexcept { return code_; }

private:
    HostErrorCode code_;
};

// 76-D6: the daemon-side stale-socket reclaim probe's outcome. The bind-time
// sidecar flock makes `Residue` safe: any connectable node that does not speak
// for this workspace is provably residue, not a live daemon.
enum class SocketProbeResult : std::uint8_t {
    Free,           // no inode at the path (or lstat failed); safe to bind
    Refused,        // connect(2) => ECONNREFUSED; safe to unlink + bind
    Residue,        // connected but no valid ymh hello for this workspace
    LiveYmhDaemon,  // connected and a hello named this workspace
};

// 76-D6 / 87-D1: bounded non-blocking connect + authenticated `host.hello`
// within `deadline`. Mints a throwaway ClientInstanceId and declares
// `ClientRole::Observer` (87-D2, owns nothing). `LiveYmhDaemon` iff
// `names_live_daemon(hello, workspace, expected_boot_id)`; otherwise `Residue`.
// An empty `expected_boot_id` is a workspace-only accept (never `Residue`,
// 87-F2). Concrete caller: `TransportServer::start`.
[[nodiscard]] SocketProbeResult probe_existing_socket(
    const std::string& socket_path, const WorkspaceId& workspace,
    const HostBootId& expected_boot_id, std::chrono::steady_clock::time_point deadline);

class TransportServer {
public:
    TransportServer(ProtocolServer& server, std::string socket_path,
                    TransportLimits limits = {});

    // Additive (04 daemon loop ownership, 14 E-P3): run on a caller-owned
    // io_context so the daemon can share one loop with the PTY pump.
    TransportServer(ProtocolServer& server, std::string socket_path,
                    asio::io_context& io, TransportLimits limits = {});

    ~TransportServer();

    TransportServer(const TransportServer&) = delete;
    TransportServer& operator=(const TransportServer&) = delete;

    // 87-D1/87-A5: `expected_predecessor_boot_id` is the boot nonce of the claim
    // this daemon is replacing; it bounds what counts as a live peer at reclaim
    // time. Defaulted so existing callers/tests keep compiling (empty => the
    // probe is a workspace-only accept, 87-F2).
    void start(const HostBootId& expected_predecessor_boot_id = {});
    void stop();

    // Invoked on the io runner thread immediately before `run()`. Lets the
    // daemon bind an `AsioExecutor`'s thread affinity (14 §5.1, E-P3).
    void setRunnerStartHook(std::function<void()> hook) {
        on_runner_start_ = std::move(hook);
    }

    // D1: marshal `fn` onto the transport's io thread. Safe from any thread.
    // Returns false (and drops `fn`) before start() or after stop() has begun.
    bool post(std::function<void()> fn);

    // D1: the transport's io_context, for constructing dependent steady_timers
    // and scheduling on the same thread. Never run() it from the caller; the
    // transport owns the single runner thread.
    [[nodiscard]] asio::io_context& io() noexcept { return *io_; }

    [[nodiscard]] bool running() const noexcept {
        return started_.load() && !stopping_.load();
    }
    [[nodiscard]] const std::string& socketPath() const noexcept { return socket_path_; }

private:
    void do_accept();
    [[nodiscard]] bool socket_path_too_long() const;

    ProtocolServer&                          server_;
    std::string                              socket_path_;
    TransportLimits                          limits_;
    std::unique_ptr<asio::io_context>        owned_io_;
    asio::io_context*                        io_ = nullptr;
    asio::local::stream_protocol::acceptor   acceptor_;
    asio::steady_timer                       accept_retry_timer_;
    std::chrono::steady_clock::time_point    last_accept_error_log_{};
    std::thread                              thread_;
    std::atomic<bool>                        stopping_{false};
    std::atomic<bool>                        started_{false};
    std::mutex                               post_mutex_;
    std::optional<ino_t>                     own_inode_;
    std::set<std::shared_ptr<SocketSession>> sessions_;
    std::function<void()>                    on_runner_start_;
};

} // namespace ymh::protocol
