#include "ymh/ui/supervisor_connection.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <utility>

#include "ymh/core/logging.hpp"
#include "ymh/core/thread_name.hpp"

namespace ymh::ui {
namespace {

[[nodiscard]] bool is_cursor_invalid(const protocol::RpcException& error) {
    return error.code() == static_cast<int>(protocol::AppCode::CursorInvalid);
}

[[nodiscard]] bool is_unknown_session(const protocol::RpcException& error) {
    return error.code() == static_cast<int>(protocol::AppCode::UnknownSession);
}

[[nodiscard]] bool is_subscription_limit(const protocol::RpcException& error) {
    return error.code() == static_cast<int>(protocol::AppCode::SubscriptionLimit);
}

} // namespace

const char* supervisor_link_state_name(SupervisorLinkState state) noexcept {
    switch (state) {
        case SupervisorLinkState::Connecting:
            return "connecting";
        case SupervisorLinkState::Attached:
            return "attached";
        case SupervisorLinkState::Detached:
            return "detached";
        case SupervisorLinkState::Dead:
            return "dead";
    }
    return "unknown";
}

SupervisorConnection::SupervisorConnection(SupervisorConnectionConfig config,
                                           SupervisorSink sink)
    : config_(std::move(config)), sink_(std::move(sink)) {}

SupervisorConnection::~SupervisorConnection() { stop(); }

void SupervisorConnection::start() {
    std::lock_guard lock(mutex_);
    if (started_) {
        return;
    }
    started_ = true;
    pump_ = std::thread([this] {
        set_current_thread_name("ymh-pump");
        pump();
    });
}

void SupervisorConnection::stop() {
    {
        std::lock_guard lock(mutex_);
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (pump_.joinable() && pump_.get_id() != std::this_thread::get_id()) {
        pump_.join();
    }
}

void SupervisorConnection::track(const SessionId& session,
                                 std::optional<protocol::EventCursor> seed_from) {
    {
        std::lock_guard lock(mutex_);
        if (std::find(tracked_.begin(), tracked_.end(), session) == tracked_.end()) {
            tracked_.push_back(session);
            ++subscribe_requests_;
        }
        if (seed_from.has_value() && cursors_.find(session) == cursors_.end()) {
            cursors_[session] = *seed_from;
        }
        subscribe_pending_ = true;
    }
    cv_.notify_all();
}

void SupervisorConnection::untrack(const SessionId& session) {
    protocol::SubscriptionId id;
    {
        std::lock_guard lock(mutex_);
        if (std::find(tracked_.begin(), tracked_.end(), session) != tracked_.end()) {
            ++unsubscribe_requests_;
        }
        tracked_.erase(std::remove(tracked_.begin(), tracked_.end(), session), tracked_.end());
        if (const auto it = subscriptions_.find(session); it != subscriptions_.end()) {
            id = it->second;
            subscriptions_.erase(it);
        }
        subscribed_.erase(session);
        cursors_.erase(session);
    }
    if (id.value != 0) {
        // 58-A6/E28: best-effort release, marshalled onto the pump thread so the
        // fd is only ever touched there (the `HostConnection` contract).
        submit(std::string(protocol::method::kEventUnsubscribe),
               nlohmann::json{{"subscription", id.value}}, nullptr);
    }
}

void SupervisorConnection::submit(std::string method, nlohmann::json params, ReplyFn reply) {
    submit(std::move(method), std::move(params), std::move(reply), config_.request_timeout);
}

void SupervisorConnection::submit(std::string method, nlohmann::json params, ReplyFn reply,
                                  std::chrono::milliseconds timeout) {
    {
        std::lock_guard lock(mutex_);
        if (stop_requested_) {
            if (reply) {
                reply(SupervisorReply{false, {}, 0, "supervisor connection stopped"});
            }
            return;
        }
        if (config_.max_queued_requests != 0 &&
            requests_.size() >= config_.max_queued_requests) {
            if (reply) {
                reply(SupervisorReply{false, {}, 0, "too many in-flight supervisor requests"});
            }
            return;
        }
        requests_.push_back(PendingRequest{std::move(method), std::move(params), std::move(reply),
                                           timeout});
    }
    cv_.notify_all();
}

SupervisorLinkState SupervisorConnection::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}

bool SupervisorConnection::attached() const { return state() == SupervisorLinkState::Attached; }

protocol::ClientId SupervisorConnection::clientId() const {
    std::lock_guard lock(mutex_);
    return client_id_;
}

std::optional<protocol::EventCursor> SupervisorConnection::cursor(const SessionId& session) const {
    std::lock_guard lock(mutex_);
    const auto it = cursors_.find(session);
    if (it == cursors_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::uint64_t SupervisorConnection::attachCount() const {
    std::lock_guard lock(mutex_);
    return attach_count_;
}

std::size_t SupervisorConnection::subscribe_requests() const {
    std::lock_guard lock(mutex_);
    return subscribe_requests_;
}

std::size_t SupervisorConnection::unsubscribe_requests() const {
    std::lock_guard lock(mutex_);
    return unsubscribe_requests_;
}

bool SupervisorConnection::subscribed(const SessionId& session) const {
    std::lock_guard lock(mutex_);
    return subscribed_.find(session) != subscribed_.end();
}

void SupervisorConnection::forceReconnect() {
    {
        std::lock_guard lock(mutex_);
        force_reconnect_ = true;
    }
    cv_.notify_all();
}

bool SupervisorConnection::waitUntil(const std::function<bool()>& predicate,
                                     std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (predicate()) {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return predicate();
        }
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, std::min(std::chrono::milliseconds{20},
                                    std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - now)));
    }
}

bool SupervisorConnection::waitForState(SupervisorLinkState state,
                                        std::chrono::milliseconds timeout) {
    return waitUntil([this, state] { return this->state() == state; }, timeout);
}

bool SupervisorConnection::stopping() const {
    std::lock_guard lock(mutex_);
    return stop_requested_;
}

void SupervisorConnection::set_state(SupervisorLinkState state, std::string detail) {
    {
        std::lock_guard lock(mutex_);
        state_ = state;
        state_detail_ = detail;
        ++state_generation_;
    }
    cv_.notify_all();
    if (sink_.on_state) {
        sink_.on_state(state, detail);
    }
}

bool SupervisorConnection::attempt_attach() {
    set_state(SupervisorLinkState::Connecting, "handshake in flight");
    if (!protocol::role_matches_profile(config_.role, config_.profile)) {
        set_state(SupervisorLinkState::Dead, "role/profile mismatch");
        return false;
    }
    auto connection = std::make_unique<protocol::HostConnection>();
    try {
        connection->connect(config_.socket_path);
        const protocol::HelloResult hello = connection->handshake(
            config_.profile, config_.client_instance, config_.role, config_.handshake_timeout,
            config_.config_digest);
        if (!protocol::names_live_daemon(hello, protocol::WorkspaceId{config_.workspace.value},
                                         protocol::HostBootId{config_.expected_boot_id})) {
            connection->close();
            set_state(SupervisorLinkState::Dead, "attach identity mismatch");
            return false;
        }
        {
            std::lock_guard lock(mutex_);
            subscribed_.clear();
            subscriptions_.clear();
            client_id_ = hello.client_id;
        }
        connection_ = std::move(connection);
    } catch (const std::exception& error) {
        if (connection != nullptr) {
            connection->close();
        }
        set_state(SupervisorLinkState::Dead, error.what());
        return false;
    }

    // Complete the subscribe phase before publishing `Attached`, then bump the
    // generation and switch state. `Attached` and `attachCount()` are both
    // mutex-guarded, so a waiter that observes `Attached` (or a count of N)
    // observes a fully attached link whose resubscribe requests were already
    // sent. Publishing `Attached`/the count before `subscribe_tracked()` let
    // observers see a link with no resubscription yet.
    subscribe_tracked();
    {
        std::lock_guard lock(mutex_);
        ++attach_count_;
    }
    set_state(SupervisorLinkState::Attached, "hello accepted");
    return true;
}

void SupervisorConnection::subscribe_tracked() {
    std::vector<SessionId> pending;
    {
        std::lock_guard lock(mutex_);
        for (const SessionId& session : tracked_) {
            if (subscribed_.find(session) == subscribed_.end()) {
                pending.push_back(session);
            }
        }
    }
    for (const SessionId& session : pending) {
        subscribe_one(session);
    }
}

void SupervisorConnection::subscribe_one(const SessionId& session) {
    protocol::StreamFrom from;
    {
        std::lock_guard lock(mutex_);
        const auto it = cursors_.find(session);
        if (it != cursors_.end()) {
            from.kind = protocol::StreamFrom::Kind::Cursor;
            from.cursor = it->second;
        } else {
            from.kind = protocol::StreamFrom::Kind::Beginning;
        }
    }

    nlohmann::json params;
    protocol::to_json(params, protocol::SubscribeParams{session, from});
    try {
        const nlohmann::json result = connection_->request(
            protocol::method::kEventSubscribe, params, config_.request_timeout);
        protocol::SubscribeResult subscribed;
        protocol::from_json(result, subscribed);
        record_subscription(session, subscribed.subscription);
        return;
    } catch (const protocol::RpcException& error) {
        if (is_unknown_session(error) || is_subscription_limit(error)) {
            {
                std::lock_guard lock(mutex_);
                subscribed_.insert(session);
            }
            cv_.notify_all();
            if (sink_.on_subscribe_error) {
                sink_.on_subscribe_error(
                    session, is_unknown_session(error) ? "unknown session" : "subscription limit");
            }
            return;
        }
        if (!is_cursor_invalid(error)) {
            return;
        }
    } catch (const std::exception&) {
        return;
    }

    // D20.5: drop the cursor and re-subscribe from `beginning`, never `now`.
    {
        std::lock_guard lock(mutex_);
        cursors_.erase(session);
    }
    protocol::StreamFrom beginning;
    beginning.kind = protocol::StreamFrom::Kind::Beginning;
    nlohmann::json retry;
    protocol::to_json(retry, protocol::SubscribeParams{session, beginning});
    try {
        const nlohmann::json result = connection_->request(
            protocol::method::kEventSubscribe, retry, config_.request_timeout);
        protocol::SubscribeResult subscribed;
        protocol::from_json(result, subscribed);
        record_subscription(session, subscribed.subscription);
    } catch (const std::exception&) {
        // Left unsubscribed; the next reconnect retries the whole phase.
    }
}

void SupervisorConnection::record_subscription(const SessionId& session,
                                               protocol::SubscriptionId subscription) {
    protocol::SubscriptionId created;
    {
        std::lock_guard lock(mutex_);
        if (std::find(tracked_.begin(), tracked_.end(), session) != tracked_.end()) {
            subscriptions_[session] = subscription;
            subscribed_.insert(session);
        } else {
            created = subscription;
        }
    }
    if (created.value != 0) {
        // 58-A6: `untrack` ran while the subscribe was in flight and found no
        // id, so release the just-created subscription here.
        nlohmann::json release{{"subscription", created.value}};
        try {
            static_cast<void>(connection_->request(protocol::method::kEventUnsubscribe,
                                                   release, config_.request_timeout));
        } catch (const std::exception&) {
        }
    }
    cv_.notify_all();
}

void SupervisorConnection::dispatch(const protocol::Notification& notification) {
    if (notification.method == protocol::notify::kEventStream) {
        const auto stream = notification.params.get<protocol::StreamNotification>();
        const protocol::SessionEnvelope& envelope = stream.envelope;
        if (envelope.event_skipped) {
            // 29-D5 / 29 §3.3 Axis B / 29-I3: an unknown wire event type is
            // skipped, not fatal. Advance the per-session cursor to the
            // notification's cursor so a reconnect never replays the poison
            // pill, and never call on_envelope.
            category_logger(LogCategory::Network)
                .warn("skipping unknown wire event type for session " +
                      envelope.session.value);
            std::lock_guard lock(mutex_);
            cursors_[envelope.session] = stream.cursor;
            return;
        }
        if (envelope.session != envelope.event.session_id) {
            return;
        }
        // Advance the cursor BEFORE handing the envelope to the sink. The
        // cursor is the resume position for the last delivered event, so a
        // consumer that observes the envelope (e.g. from `on_envelope`) must
        // already observe its cursor; writing it afterwards let a reader see
        // the envelope with no/older cursor and re-request from `beginning`.
        {
            std::lock_guard lock(mutex_);
            cursors_[envelope.session] = stream.cursor;
        }
        if (sink_.on_envelope) {
            sink_.on_envelope(envelope, stream.replay, stream.cursor);
        }
        return;
    }
    if (notification.method == protocol::notify::kEventLive) {
        const auto live = notification.params.get<protocol::LiveNotification>();
        const protocol::SessionEnvelope& envelope = live.envelope;
        if (envelope.event_skipped || envelope.session != envelope.event.session_id) {
            return;
        }
        if (sink_.on_envelope) {
            sink_.on_envelope(envelope, false, std::nullopt);
        }
        return;
    }
    if (notification.method == protocol::notify::kPermissionRequest) {
        const auto request = notification.params.get<protocol::PermissionRequest>();
        if (sink_.on_permission) {
            sink_.on_permission(request);
        }
        return;
    }
    if (notification.method == protocol::notify::kPermissionResolved) {
        const auto notice = notification.params.get<protocol::PermissionResolvedNotice>();
        if (sink_.on_permission_resolved) {
            sink_.on_permission_resolved(notice);
        }
        return;
    }
    if (notification.method == protocol::notify::kHostEvent) {
        const auto notice = notification.params.get<protocol::HostNotice>();
        if (sink_.on_notice) {
            sink_.on_notice(notice);
        }
    }
}

void SupervisorConnection::process_requests() {
    std::vector<PendingRequest> batch;
    {
        std::lock_guard lock(mutex_);
        batch.swap(requests_);
    }
    for (std::size_t index = 0; index < batch.size(); ++index) {
        PendingRequest& request = batch[index];
        SupervisorReply reply;
        bool link_lost = false;
        protocol::ConnectionErrorKind lost_kind = protocol::ConnectionErrorKind::Other;
        try {
            reply.ok = true;
            const std::chrono::milliseconds timeout =
                request.timeout.count() > 0 ? request.timeout : config_.request_timeout;
            reply.result =
                connection_->request(request.method, std::move(request.params), timeout);
        } catch (const protocol::RpcException& error) {
            reply.ok = false;
            reply.error_code = error.code();
            reply.error = error.what();
        } catch (const protocol::ConnectionError& error) {
            // 87-D4/87-I9: never the raw transport `what()`; a link-loss kind
            // additionally transitions the link to `Dead` and reconnects, while
            // `Timeout` (non-link-loss) leaves the link `Attached`.
            reply.ok = false;
            reply.error = std::string{protocol::describe_connection_loss(error.kind())};
            if (error.is_link_loss()) {
                link_lost = true;
                lost_kind = error.kind();
            }
        } catch (const std::exception& error) {
            reply.ok = false;
            reply.error = error.what();
        }
        if (request.reply) {
            request.reply(std::move(reply));
        }
        {
            std::lock_guard lock(mutex_);
            ++state_generation_;
        }
        cv_.notify_all();
        if (link_lost) {
            const std::string detail{protocol::describe_connection_loss(lost_kind)};
            for (std::size_t rest = index + 1; rest < batch.size(); ++rest) {
                if (batch[rest].reply) {
                    batch[rest].reply(SupervisorReply{false, {}, 0, detail});
                }
            }
            handle_disconnect(detail);
            return;
        }
        if (connection_ == nullptr || !connection_->isConnected()) {
            // 46-D7 / O-H3: the reply guarantee is structural, not assumed.
            // Answer every remaining request in this batch so a `session.resume`
            // queued behind a failing request always gets a terminal reply (and
            // the supervisor's resume refcount is released); `handle_disconnect`
            // then drains anything submitted while this batch was processing.
            for (std::size_t rest = index + 1; rest < batch.size(); ++rest) {
                if (batch[rest].reply) {
                    batch[rest].reply(SupervisorReply{false, {}, 0, "connection lost"});
                }
            }
            handle_disconnect("connection lost while awaiting a reply");
            return;
        }
    }
}

void SupervisorConnection::maybe_ping() {
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(mutex_);
        if (now - last_ping_ < config_.ping_interval) {
            return;
        }
        last_ping_ = now;
    }
    try {
        static_cast<void>(
            connection_->request(protocol::method::kHostPing, nlohmann::json::object(),
                                 config_.request_timeout));
    } catch (const protocol::ConnectionError& error) {
        // 87-D4/87-I9: a ping that dies on the wire is a classified link loss,
        // never the raw transport string.
        handle_disconnect(std::string{protocol::describe_connection_loss(error.kind())});
    } catch (const std::exception& error) {
        handle_disconnect(std::string("ping failed: ") + error.what());
    }
}

void SupervisorConnection::handle_disconnect(const std::string& detail) {
    if (connection_ != nullptr) {
        connection_->close();
    }
    {
        std::lock_guard lock(mutex_);
        subscribed_.clear();
        subscriptions_.clear();
        client_id_ = protocol::ClientId{};
    }
    // 46-D7 / O-H3: drain requests submitted while a batch was in flight, with
    // the same terminal reply, so no request is ever abandoned without a reply.
    std::vector<PendingRequest> pending;
    {
        std::lock_guard lock(mutex_);
        pending.swap(requests_);
    }
    for (PendingRequest& request : pending) {
        if (request.reply) {
            request.reply(SupervisorReply{false, {}, 0, "connection lost"});
        }
    }
    set_state(SupervisorLinkState::Dead, detail);
}

void SupervisorConnection::pump() {
    set_state(SupervisorLinkState::Connecting, "starting");
    while (true) {
        bool reconnect = false;
        bool pending_subscribe = false;
        {
            std::lock_guard lock(mutex_);
            if (stop_requested_) {
                break;
            }
            reconnect = force_reconnect_;
            force_reconnect_ = false;
            pending_subscribe = subscribe_pending_;
            subscribe_pending_ = false;
        }
        if (reconnect) {
            if (connection_ != nullptr) {
                connection_->close();
            }
            {
                std::lock_guard lock(mutex_);
                subscribed_.clear();
                subscriptions_.clear();
            }
            set_state(SupervisorLinkState::Dead, "reconnect requested");
        }

        if (!attached()) {
            if (!attempt_attach()) {
                std::unique_lock lock(mutex_);
                cv_.wait_for(lock, config_.reconnect_backoff,
                             [this] { return stop_requested_; });
                continue;
            }
        } else if (pending_subscribe) {
            subscribe_tracked();
        }

        process_requests();
        if (!attached()) {
            continue;
        }
        maybe_ping();
        if (!attached()) {
            continue;
        }
        try {
            const std::optional<protocol::Notification> notification =
                connection_->nextNotification(config_.poll_interval);
            if (notification.has_value()) {
                dispatch(*notification);
            } else if (connection_ == nullptr || !connection_->isConnected()) {
                handle_disconnect("connection closed");
            }
        } catch (const std::exception& error) {
            handle_disconnect(error.what());
        }
    }

    std::vector<PendingRequest> pending;
    {
        std::lock_guard lock(mutex_);
        pending.swap(requests_);
    }
    for (PendingRequest& request : pending) {
        if (request.reply) {
            request.reply(SupervisorReply{false, {}, 0, "supervisor connection stopped"});
        }
    }
    if (connection_ != nullptr) {
        connection_->close();
        connection_.reset();
    }
    set_state(SupervisorLinkState::Detached, "stopped");
}

} // namespace ymh::ui
