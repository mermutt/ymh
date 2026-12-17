#pragma once

// In-process protocol engine (docs/design/05-transport.md).
//
// `ProtocolServer` owns everything above the socket: handshake negotiation,
// per-connection profiles, method dispatch, event multiplexing, per-session
// ordered delivery, opaque-cursor resume, reconnect supersede, and bounded
// per-client backpressure. The socket layer (spec 04's acceptor, wrapped by
// `TransportServer`) only moves bytes: it calls `openConnection`/`receiveBytes`
// and installs a `SendFn`/`DropFn`.
//
// Dispatch is serialized: every `receiveBytes`, `onEventCommitted`, and host
// notification runs on the owning thread, which is what makes per-session
// ordering (T6) and atomic subscribe (T8) hold without a second lock.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "ymh/core/event.hpp"
#include "ymh/transport/host.hpp"
#include "ymh/transport/json_rpc.hpp"
#include "ymh/transport/protocol.hpp"

namespace ymh::protocol {

using SendFn = std::function<void(ClientId, std::string)>;
using DropFn = std::function<void(ClientId, std::string)>;

struct ProtocolServerConfig {
    TransportLimits limits;
    std::uint32_t   uid{0};
    WorkspaceId     workspace;
    HostBootId      boot_id;
    HostPid         pid{0};
    // Additive build/config identity reported in every `host.hello`.
    std::string     build;          // YMH_VERSION; empty when unknown
    std::string     config_digest;  // 16 hex chars; empty when unknown
    std::function<std::size_t()> active_turns;  // in-flight turns, io thread
    // Called on the transport io thread when an attaching client reports a
    // different known config digest. The daemon re-reads the layered config so
    // a deferred restart still applies permission edits; the callback must be
    // fast and must not throw.
    std::function<void()> refresh_permissions;
};

// D4/E3: the same-UID trust boundary (05 §4.2) compares against the daemon's
// real uid. The `ProtocolServerConfig::uid{0}` default is a sentinel and must
// never reach a live server; daemon construction sets `uid = current_uid()`.
[[nodiscard]] std::uint32_t current_uid() noexcept;

class ProtocolServer {
public:
    ProtocolServer(TransportHost& host, ProtocolServerConfig config);

    ProtocolServer(const ProtocolServer&) = delete;
    ProtocolServer& operator=(const ProtocolServer&) = delete;

    [[nodiscard]] ClientId openConnection(std::uint32_t peer_uid, std::int32_t peer_pid,
                                          SendFn send, DropFn drop);
    void receiveBytes(ClientId id, std::string_view bytes);
    void closeConnection(ClientId id);
    void onFrameWritten(ClientId id, std::size_t bytes);

    void onEventCommitted(const EventRecord& record);
    void onLiveEvent(const Event& event);
    void onSessionCreated(const SessionId& session);
    void onSessionClosed(const SessionId& session, std::string reason);
    void onLeaseLost(const SessionId& session, std::string detail);
    void onDaemonShuttingDown(std::string detail);
    void onMcpServerStatus(std::string detail);
    // Attention request from any session: broadcast to every Interactive
    // connection, not only the subscribers of the source session.
    void onNotification(const SessionId& session, std::string detail);
    // 82-D9: emits HostNotice{HandoffResult} to Interactive connections on the
    // transport io thread. Caller: the daemon's marshalled HandoffNoticeForwarder.
    void onHandoffResult(const SessionId& session, std::string detail);
    void onPermissionRequest(const PermissionRequest& request);
    // 95-D1: emits `permission.resolved` to every Interactive connection that
    // received the matching request (same predicate, 95-D2).
    void onPermissionResolved(const PermissionResolvedNotice& notice);

    [[nodiscard]] std::size_t attachedClients() const;
    [[nodiscard]] bool hasClient(ClientId id) const;
    [[nodiscard]] std::optional<ServerProfile> profileOf(ClientId id) const;
    [[nodiscard]] std::optional<ClientInstanceId> instanceOf(ClientId id) const;
    [[nodiscard]] std::optional<ClientRole> roleOf(ClientId id) const;

    // 16 §7.4: the `host.ownership` view for the CALLING connection (io thread).
    // `caller` is the dispatching connection's ClientId, never a wire param; the
    // requester's ClientInstanceId is read from its connection (O-L1). No
    // clock/ttl parameters: the fresh set is the watchdog's precomputed
    // immutable snapshot (§5.1), so no freshness math happens here.
    [[nodiscard]] OwnershipView ownershipView(ClientId caller) const;
    [[nodiscard]] std::size_t subscriptionCount(ClientId id) const;
    [[nodiscard]] std::size_t outstandingBytes(ClientId id) const;
    [[nodiscard]] bool isDropped(ClientId id) const;
    [[nodiscard]] bool isHandshaken(ClientId id) const;

    // Additive: marshal `fn` back onto the owning io thread. The daemon wires
    // this to `TransportServer::post`; when unset (unit tests), a replay runs
    // to completion synchronously. The subscribe replay yields one batch per
    // post so a large session cannot monopolize the io thread.
    using PostFn = std::function<void(std::function<void()>)>;
    void setPost(PostFn post) { post_ = std::move(post); }

    // D19.3: attached Interactive connections subscribed to `session`. Carries
    // the same single-thread contract as every other accessor: io thread only.
    [[nodiscard]] std::size_t sessionSubscriberCount(const SessionId& session) const;

    // D19.4: invoked as `observer(session, client)` exactly once at the tail of
    // `handle_subscribe`, after the subscription is installed, and only for
    // Interactive connections (never on the replay-only early return). Runs
    // synchronously on the io/dispatch thread; must not block or re-enter
    // request dispatch.
    using SubscribeObserver = std::function<void(const SessionId&, ClientId)>;
    void set_subscribe_observer(SubscribeObserver observer);

    // 16 §7.4 (O-M3/R-M1): io-thread liveness sink, invoked at hello completion,
    // on every inbound frame, and on drop. It counts only roles
    // {Supervisor, Automation} — an Observer never holds the daemon alive.
    using OwnerLivenessSink = std::function<void(std::size_t live_owners,
                                                 std::chrono::steady_clock::time_point last_frame)>;
    void set_owner_liveness_sink(OwnerLivenessSink sink);

    // E19: blocks the calling (non-io) thread until every attached client's
    // outbound queue is empty, or `grace` elapses. Returns true iff fully
    // drained. Never reads `connections_` off the io thread.
    bool waitForDrain(std::chrono::milliseconds grace);

    // 76-A9 (gate H1): read-only accessor for the configured workspace. Caller:
    // `TransportServer::start`, via `probe_existing_socket(path, server_.workspace(), ...)`.
    [[nodiscard]] const WorkspaceId& workspace() const noexcept { return config_.workspace; }

private:
    struct Subscription {
        SessionId session;
    };

    struct Connection {
        ClientId                 id;
        std::uint32_t            peer_uid{0};
        std::int32_t             peer_pid{0};
        bool                     hello_done{false};
        bool                     dropped{false};
        bool                     close_when_drained{false};
        // 87-D3: the reason a graceful drain-close reports to the `DropFn`;
        // empty for the pre-existing "closed" path (host.detach, shutdown).
        std::string              close_reason;
        bool                     pumping{false};
        bool                     suppress_response{false};
        ServerProfile            profile{ServerProfile::Interactive};
        ClientRole               role{ClientRole::Supervisor};
        ClientInstanceId         instance;
        std::chrono::steady_clock::time_point last_frame_at{};
        std::string              read_buffer;
        std::deque<std::string>  outbound;
        std::size_t              outstanding{0};
        std::set<std::string>    batch_in_flight;
        std::map<std::uint64_t, Subscription> subscriptions;
        SendFn                   send;
        DropFn                   drop;
    };

    Connection* find(ClientId id);

    void handle_body(Connection& conn, std::string_view body);
    void dispatch_request(Connection& conn, const Request& request);
    void dispatch_notification(Connection& conn, const Notification& notification);

    std::optional<nlohmann::json> handle_hello(Connection& conn, const Request& request);
    void handle_method(Connection& conn, const Request& request, std::string_view method_name);
    void handle_subscribe(Connection& conn, const Request& request, bool replay_only);

    // One in-flight subscribe catch-up. `handle_subscribe` sends the
    // SubscribeResult immediately, then replays the log in `kReplayBatch`
    // chunks, posting one continuation per chunk when a post hook is wired.
    struct ReplayState {
        ClientId      client;
        std::uint64_t subscription = 0;
        SessionId     session;
        Sequence      after = 0;
        bool          replay_only = false;
    };
    void advance_replay(std::shared_ptr<ReplayState> state);

    // 95-D2: the single fan-out predicate shared by `onPermissionRequest` and
    // `onPermissionResolved` (dropped? hello done? Interactive? subscribed?).
    [[nodiscard]] bool is_subscribed_interactive(const Connection& conn,
                                                 const SessionId& session) const;

    // Attention notices are host-wide. When no Interactive client is attached
    // yet (a daemon restart resumes watched monitors before the TUI connects),
    // spool them and deliver on the next Interactive `host.hello`.
    void flush_pending_notifications(Connection& conn);

    void respond(Connection& conn, const RequestId& id, nlohmann::json result);
    void respond_error(Connection& conn, const RequestId& id, int code, std::string message,
                       nlohmann::json data = {});

    void enqueue(Connection& conn, const nlohmann::json& message);
    void enqueue_frame(Connection& conn, std::string frame);
    void pump(Connection& conn);
    void maybe_close_after_drain(Connection& conn);
    void drop_client(Connection& conn, std::string reason);
    void end_subscriptions(Connection& conn, const SessionId& session, std::string reason);

    // 87-D3: deliver the close-reason frames for a handshaked connection, then
    // drain and close. Falls back to `drop_client` when nothing can be delivered
    // (`conn.dropped || !conn.hello_done || !conn.send`). Caller: the supersede
    // path in `handle_hello`.
    void graceful_drop(Connection& conn, std::string reason);
    // 87-D3/L2: end EVERY subscription on the connection (the shipped
    // `end_subscriptions` is session-scoped). Caller: `graceful_drop`.
    void end_all_subscriptions(Connection& conn, std::string reason);
    void publish_owner_liveness();

    // 16 §4.4 (O-H2): io-thread admission pre-check run BEFORE requestShutdown
    // latches Draining. `caller` is the dispatching connection; `reason` is the
    // parsed wire reason. `daemon_stop` bypasses the owner checks but still
    // honours the in-flight-turn safety gate unless `force` is carried in the
    // request payload (`host.shutdown{reason: daemon_stop, force: true}`).
    [[nodiscard]] bool admit_shutdown(const Connection& caller, ShutdownReason reason,
                                      bool force = false) const;

    [[nodiscard]] HostStatus compose_status(const Connection& conn) const;
    [[nodiscard]] nlohmann::json stream_notification(SubscriptionId subscription, bool replay,
                                                     const EventRecord& record);
    [[nodiscard]] bool session_known(const SessionId& session) const;
    void signal_drain_progress();

    TransportHost&        host_;
    ProtocolServerConfig  config_;
    std::map<std::uint64_t, Connection> connections_;
    // Bounded io-thread spool: attention notices produced while no Interactive
    // client was attached. Flushed once to the next Interactive hello.
    std::deque<HostNotice> pending_notifications_;
    std::uint64_t         next_client_{1};
    std::uint64_t         next_subscription_{1};

    SubscribeObserver            subscribe_observer_;
    OwnerLivenessSink            owner_liveness_sink_;
    PostFn                       post_;
    bool                         shutdown_notice_emitted_{false};
    std::atomic<std::size_t>     outstanding_total_{0};
    std::mutex                   drain_mutex_;
    std::condition_variable      drain_cv_;
};

} // namespace ymh::protocol
