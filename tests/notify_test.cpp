#include <gtest/gtest.h>

#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "test_support.hpp"

#include "ymh/cli/wiring.hpp"
#include "ymh/config/config.hpp"
#include "ymh/core/event_bus.hpp"
#include "ymh/core/logger.hpp"
#include "ymh/core/tty.hpp"
#include "ymh/execution/environment.hpp"
#include "ymh/execution/output.hpp"
#include "ymh/execution/resource_governor.hpp"
#include "ymh/policy/permission_policy.hpp"
#include "ymh/session/events.hpp"
#include "ymh/session/session_persistence.hpp"
#include "ymh/tools/builtin_tools.hpp"
#include "ymh/tools/tool_context.hpp"

namespace {

using namespace ymh;
using ymh_test::TempWorkspace;
using ymh_test::fresh_uuid;
using ymh_test::root_header;

class NotifyToolTest : public ::testing::Test {
protected:
    NotifyToolTest()
        : store_(SessionPersistence::open(workspace_.persistence())),
          header_(root_header(workspace_.root, fresh_uuid())) {
        store_->create(header_);
        if (!store_->acquireLease(header_.id)) {
            throw std::runtime_error("notify test: cannot acquire session lease");
        }
        session_ = std::make_unique<Session>(header_, *store_, bus_);
        subscription_ = bus_.subscribe([this](const Event& event) {
            if (event.type == EventType::Notification) {
                notifications_.push_back(event);
            }
        });
    }

    ToolResult run_tool(std::string message) {
        ToolContext context(environment_, *session_, logger_, CancellationToken{}, governor_,
                            output_, permission_, ToolCallId{"call-1"}, TurnId{1}, StepId{1},
                            std::nullopt);
        return tool_->execute(context, ToolArguments{nlohmann::json{{"message", std::move(message)}}})
            .get();
    }

    TempWorkspace                       workspace_;
    std::unique_ptr<SessionPersistence> store_;
    SessionHeader                       header_;
    EventBus                            bus_;
    std::unique_ptr<Session>            session_;
    Subscription                        subscription_;
    std::vector<Event>                  notifications_;
    LocalEnvironment                    environment_{workspace_.root};
    NullLogger                          logger_;
    ResourceGovernor                    governor_;
    StaticPermissionHandle              permission_{payload::PermissionDecisionKind::Allow};
    CallOutputSink                      output_{1u << 20, nullptr};
    std::unique_ptr<Tool>               tool_ = make_notify_tool();
};

TEST(NotificationEvent, WireNameAndPayloadRoundTrip) {
    EXPECT_EQ(wire_name(EventType::Notification), "notification");
    EXPECT_EQ(parse_event_type("notification"), EventType::Notification);

    const payload::Notification note{"3 new mChat mentions"};
    const nlohmann::json        json = note;
    EXPECT_EQ(json.at("message"), "3 new mChat mentions");

    const payload::Notification decoded = json.get<payload::Notification>();
    EXPECT_EQ(decoded.message, "3 new mChat mentions");
}

TEST(NotificationPermission, DefaultsToAllowAndHonoursOverrides) {
    PermissionRequest request;
    request.tool          = "notify";
    request.root          = "/ws";
    request.roots         = {std::filesystem::path{"/ws"}};
    request.sandbox       = SandboxMode::WorkspaceWrite;
    request.session.value = "session-1";

    Config config;
    {
        const RulePermissionPolicy policy(to_permission_config(config));
        EXPECT_EQ(policy.evaluate(request), PolicyVerdict::Allow);
    }

    config.permissions.notify = "ask";
    {
        const RulePermissionPolicy policy(to_permission_config(config));
        EXPECT_EQ(policy.evaluate(request), PolicyVerdict::Ask);
    }

    config.permissions.notify = "deny";
    {
        const RulePermissionPolicy policy(to_permission_config(config));
        EXPECT_EQ(policy.evaluate(request), PolicyVerdict::Deny);
    }
}

TEST_F(NotifyToolTest, SchemaIsNonDestructiveAndParallelSafe) {
    const ToolSchema schema = tool_->schema();
    EXPECT_EQ(schema.name.value, "notify");
    EXPECT_FALSE(schema.destructive);
    EXPECT_EQ(schema.concurrency, ToolConcurrencyMode::ParallelSafe);
    ASSERT_TRUE(schema.input_schema.contains("required"));
    EXPECT_EQ(schema.input_schema.at("required"), nlohmann::json::array({"message"}));
}

TEST_F(NotifyToolTest, EmitsLiveNotificationForTheSession) {
    const ToolResult result = run_tool("3 new mChat mentions");
    EXPECT_EQ(result.outcome, payload::ToolOutcome::Ok);
    EXPECT_EQ(result.name, "notify");

    ASSERT_EQ(notifications_.size(), 1U);
    const Event& event = notifications_.front();
    EXPECT_EQ(event.type, EventType::Notification);
    EXPECT_EQ(event.session_id.value, header_.id.value);
    EXPECT_FALSE(event.id.value.empty());
    EXPECT_EQ(event.payload.get<payload::Notification>().message, "3 new mChat mentions");
}

TEST_F(NotifyToolTest, FlattensControlCharactersAndTrims) {
    const ToolResult result = run_tool("  hello\nworld\t\x07  ");
    EXPECT_EQ(result.outcome, payload::ToolOutcome::Ok);

    ASSERT_EQ(notifications_.size(), 1U);
    EXPECT_EQ(notifications_.front().payload.get<payload::Notification>().message,
              "hello world");
}

TEST_F(NotifyToolTest, TruncatesWithoutBreakingUtf8) {
    std::string message;
    for (int index = 0; index < 80; ++index) {
        message += "알림";
    }
    const ToolResult result = run_tool(message);
    EXPECT_EQ(result.outcome, payload::ToolOutcome::Ok);

    ASSERT_EQ(notifications_.size(), 1U);
    const std::string normalized =
        notifications_.front().payload.get<payload::Notification>().message;
    EXPECT_LE(normalized.size(), 203U);
    bool lost = false;
    EXPECT_EQ(sanitize_utf8(normalized, lost), normalized);
    EXPECT_FALSE(lost);
}

TEST_F(NotifyToolTest, RejectsAnEmptyMessage) {
    EXPECT_THROW(run_tool("   \n\t "), ToolError);
    EXPECT_TRUE(notifications_.empty());
}

TEST(TerminalBell, RedirectedDescriptorIsANoOp) {
    EXPECT_FALSE(write_bell(-1));
    int descriptors[2] = {-1, -1};
    ASSERT_EQ(::pipe(descriptors), 0);
    EXPECT_FALSE(write_bell(descriptors[1]));
    ::close(descriptors[0]);
    ::close(descriptors[1]);
}

TEST(TerminalBell, WritesBelToAPty) {
    const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) {
        GTEST_SKIP() << "posix_openpt is unavailable";
    }
    if (::grantpt(master) != 0 || ::unlockpt(master) != 0) {
        ::close(master);
        GTEST_SKIP() << "cannot grant/unlock the pty";
    }
    char* name = ::ptsname(master);
    if (name == nullptr) {
        ::close(master);
        GTEST_SKIP() << "ptsname failed";
    }
    const int slave = ::open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        ::close(master);
        GTEST_SKIP() << "cannot open the pty slave";
    }

    EXPECT_TRUE(write_bell(slave));
    char byte = 0;
    EXPECT_EQ(::read(master, &byte, 1), 1);
    EXPECT_EQ(byte, '\a');

    ::close(slave);
    ::close(master);
}

} // namespace
