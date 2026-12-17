#include <gtest/gtest.h>

#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

#include "test_support.hpp"

#include "ymh/cli/cli.hpp"
#include "ymh/transport/frame_codec.hpp"
#include "ymh/transport/host.hpp"
#include "ymh/transport/json_rpc.hpp"
#include "ymh/transport/protocol.hpp"
#include "ymh/transport/protocol_server.hpp"

namespace {

using namespace ymh;

class FakeTransportHost final : public protocol::TransportHost {
public:
    protocol::HostState state = protocol::HostState::Serving;
    std::vector<protocol::ShutdownReason> shutdown_requests;

    protocol::HostState hostState() const override { return state; }
    protocol::HostStatusInfo hostStatus() const override { return {}; }
    void requestShutdown(protocol::ShutdownReason reason) override {
        shutdown_requests.push_back(reason);
    }
    std::shared_ptr<const std::vector<protocol::ClientInstanceId>> freshOwnerSnapshot()
        const override {
        return nullptr;
    }

    std::vector<protocol::WorkspaceSummary> listWorkspaces() override { fail(); }
    protocol::WorkspaceDetail showWorkspace(const protocol::WorkspaceId&) override {
        fail();
    }
    std::vector<protocol::SessionSummary> listSessions() override { fail(); }
    protocol::SessionDetail showSession(const SessionId&) override { fail(); }
    nlohmann::json showContext(const SessionId&) override { fail(); }
    protocol::SessionCreated createSession(const nlohmann::json&) override { fail(); }
    protocol::SessionResumed resumeSession(const SessionId&) override { fail(); }
    protocol::SessionCreated forkSession(const SessionId&,
                                         std::optional<std::int64_t>) override {
        fail();
    }
    protocol::RewindTargets rewindTargets(const SessionId&) override { fail(); }
    protocol::RestoreReport restoreCode(const SessionId&, TurnId) override {
        fail();
    }
    protocol::SessionRenamedResult renameSession(const nlohmann::json&) override {
        fail();
    }
    void closeSession(const SessionId&) override { fail(); }
    void deleteSession(const SessionId&, bool, bool) override { fail(); }
    void activateSession(const SessionId&) override { fail(); }
    void suspendSession(const SessionId&) override { fail(); }
    void compactSession(const SessionId&) override { fail(); }
    void invokeCommand(const SessionId&, std::string_view,
                       CommandSource) override {
        fail();
    }
    void agentPrompt(const SessionId&, const nlohmann::json&) override { fail(); }
    void agentFollowup(const SessionId&, const nlohmann::json&) override { fail(); }
    void agentSteer(const SessionId&, const nlohmann::json&) override { fail(); }
    void agentInject(const SessionId&, const nlohmann::json&) override { fail(); }
    bool agentCancel(const SessionId&, const std::optional<std::string>&) override {
        fail();
    }
    std::string agentStatus(const SessionId&) override { fail(); }
    nlohmann::json listSkills() override { fail(); }
    nlohmann::json showSkill(const std::string&) override { fail(); }
    nlohmann::json mcpStatus() override { fail(); }
    nlohmann::json listAgents(const nlohmann::json&) override { fail(); }
    nlohmann::json selectAgent(const nlohmann::json&) override { fail(); }
    protocol::SetModeResult setSessionMode(const nlohmann::json&) override { fail(); }
    protocol::SetModelResult setSessionModel(const nlohmann::json&) override {
        fail();
    }
    bool decidePermission(const std::string&, protocol::PermissionAnswer,
                          protocol::PermissionScope) override {
        fail();
    }
    std::optional<SessionId> permissionSession(const std::string&) override {
        fail();
    }
    bool sessionExists(const SessionId&) const override { fail(); }
    std::vector<EventRecord> readEvents(const SessionId&, Sequence,
                                        std::size_t) override {
        fail();
    }
    Sequence headSequence(const SessionId&) const override { fail(); }
    std::optional<Sequence> resolveCursor(const SessionId&,
                                          const protocol::EventCursor&) const override {
        fail();
    }
    protocol::EventCursor cursorFor(const SessionId&, Sequence) const override {
        fail();
    }

private:
    [[noreturn]] static void fail() {
        throw std::logic_error("unexpected host call in shutdown admission test");
    }
};

std::string frame_for(const protocol::Request& request, std::size_t max) {
    return protocol::FrameCodec::encode(protocol::encode(request).dump(), max);
}

struct RpcOutcome {
    bool                           ok = false;
    nlohmann::json                 result;
    int                            code = 0;
    std::string                    message;
};

RpcOutcome send_request(protocol::ProtocolServer& server, protocol::ClientId client,
                        protocol::RequestId id, std::string method, nlohmann::json params,
                        std::string& outgoing, const protocol::TransportLimits& limits) {
    outgoing.clear();
    server.receiveBytes(
        client, frame_for(protocol::Request{id, method, std::move(params)},
                          limits.max_frame_bytes));
    std::vector<std::string> frames =
        protocol::FrameCodec::decode(outgoing, limits.max_frame_bytes);
    for (const std::string& body : frames) {
        protocol::Message message = protocol::parse_message(body);
        if (const auto* response = std::get_if<protocol::Response>(&message)) {
            if (protocol::request_id_key(response->id) == protocol::request_id_key(id)) {
                return RpcOutcome{true, response->result, 0, {}};
            }
        }
        if (const auto* error = std::get_if<protocol::ErrorResponse>(&message)) {
            if (protocol::request_id_key(error->id) == protocol::request_id_key(id)) {
                return RpcOutcome{false, nlohmann::json{}, error->code, error->message};
            }
        }
    }
    return {};
}

TEST(DaemonStop, InFlightTurnsRefuseDaemonStopUnlessForced) {
    FakeTransportHost host;
    std::size_t active_turns = 2;
    protocol::ProtocolServerConfig config;
    config.uid          = protocol::current_uid();
    config.workspace    = protocol::WorkspaceId{"ws-test"};
    config.boot_id      = protocol::HostBootId{"boot-test"};
    config.pid          = protocol::HostPid{::getpid()};
    config.build        = "v261217-00000000";
    config.active_turns = [&active_turns] { return active_turns; };
    protocol::ProtocolServer server(host, config);

    std::string outgoing;
    const protocol::ClientId client = server.openConnection(
        protocol::current_uid(), ::getpid(),
        [&outgoing](protocol::ClientId, std::string frame) { outgoing += frame; },
        [](protocol::ClientId, std::string) {});

    const nlohmann::json hello_params{
        {"protocol_version", protocol::kProtocolVersion},
        {"profile", "interactive"},
        {"client_instance", ymh_test::fresh_uuid()},
        {"role", "supervisor"},
        {"client_build", "v261217-00000000"},
        {"config_digest", ""},
    };
    const RpcOutcome hello = send_request(server, client, protocol::RequestId{std::int64_t{1}},
                                          std::string{protocol::method::kHostHello},
                                          hello_params, outgoing, config.limits);
    ASSERT_TRUE(hello.ok) << hello.message;

    const nlohmann::json stop_params{{"reason", "daemon_stop"}};
    const RpcOutcome refused =
        send_request(server, client, protocol::RequestId{std::int64_t{2}},
                     std::string{protocol::method::kHostShutdown}, stop_params, outgoing,
                     config.limits);
    EXPECT_FALSE(refused.ok);
    EXPECT_EQ(refused.code, protocol::code_value(protocol::AppCode::TurnsInFlight));
    EXPECT_NE(refused.message.find("turn(s) in flight"), std::string::npos);
    EXPECT_TRUE(host.shutdown_requests.empty());
    EXPECT_EQ(server.profileOf(client).has_value(), true);

    active_turns = 0;
    const RpcOutcome allowed =
        send_request(server, client, protocol::RequestId{std::int64_t{3}},
                     std::string{protocol::method::kHostShutdown}, stop_params, outgoing,
                     config.limits);
    EXPECT_TRUE(allowed.ok) << allowed.message;
    ASSERT_EQ(host.shutdown_requests.size(), 1U);
    EXPECT_EQ(host.shutdown_requests.front(), protocol::ShutdownReason::DaemonStop);
}

TEST(DaemonStop, ForcedShutdownCanCancelTurns) {
    FakeTransportHost host;
    std::size_t active_turns = 1;
    protocol::ProtocolServerConfig config;
    config.uid          = protocol::current_uid();
    config.workspace    = protocol::WorkspaceId{"ws-test"};
    config.boot_id      = protocol::HostBootId{"boot-test"};
    config.pid          = protocol::HostPid{::getpid()};
    config.build        = "v261217-00000000";
    config.active_turns = [&active_turns] { return active_turns; };
    protocol::ProtocolServer server(host, config);

    std::string outgoing;
    const protocol::ClientId client = server.openConnection(
        protocol::current_uid(), ::getpid(),
        [&outgoing](protocol::ClientId, std::string frame) { outgoing += frame; },
        [](protocol::ClientId, std::string) {});
    const RpcOutcome hello = send_request(
        server, client, protocol::RequestId{std::int64_t{1}},
        std::string{protocol::method::kHostHello},
        nlohmann::json{{"protocol_version", protocol::kProtocolVersion},
                       {"profile", "interactive"},
                       {"client_instance", ymh_test::fresh_uuid()},
                       {"role", "supervisor"},
                       {"client_build", "v261217-00000000"},
                       {"config_digest", ""}},
        outgoing, config.limits);
    ASSERT_TRUE(hello.ok) << hello.message;

    const RpcOutcome forced = send_request(
        server, client, protocol::RequestId{std::int64_t{2}},
        std::string{protocol::method::kHostShutdown},
        nlohmann::json{{"reason", "daemon_stop"}, {"force", true}}, outgoing, config.limits);
    EXPECT_TRUE(forced.ok) << forced.message;
    ASSERT_EQ(host.shutdown_requests.size(), 1U);
    EXPECT_EQ(host.shutdown_requests.front(), protocol::ShutdownReason::DaemonStop);
}

TEST(DaemonStopCli, RequiresForceAndCancelTurnsForInFlightTurns) {
    std::istringstream in;
    std::ostringstream out;
    std::ostringstream err;

    EXPECT_FALSE(daemon_stop_may_proceed(0, 0, 2, false, false, false, in, out, err, "proj"));
    EXPECT_NE(err.str().find("2 turn(s) in flight"), std::string::npos);
    EXPECT_NE(err.str().find("--force --cancel-turns"), std::string::npos);

    err.str("");
    err.clear();
    EXPECT_FALSE(daemon_stop_may_proceed(0, 0, 2, true, false, false, in, out, err, "proj"));
    EXPECT_NE(err.str().find("--force --cancel-turns"), std::string::npos);

    out.str("");
    EXPECT_TRUE(daemon_stop_may_proceed(0, 0, 2, true, true, false, in, out, err, "proj"));
    EXPECT_NE(out.str().find("cancelling 2 turn(s)"), std::string::npos);
}

TEST(DaemonStopCli, ParsesCancelTurnsFlag) {
    const CliInvocation invocation =
        parse_cli(std::vector<std::string>{"daemon", "stop", "--force", "--cancel-turns"});
    EXPECT_EQ(invocation.command, CliInvocation::Command::Daemon);
    EXPECT_TRUE(invocation.daemon_force);
    EXPECT_TRUE(invocation.daemon_cancel_turns);
}

} // namespace
