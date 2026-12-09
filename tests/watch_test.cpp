#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "test_support.hpp"

#include "ymh/agent/watch_service.hpp"
#include "ymh/agent/watch_tool.hpp"
#include "ymh/core/logger.hpp"
#include "ymh/execution/environment.hpp"
#include "ymh/execution/output.hpp"
#include "ymh/execution/resource_governor.hpp"
#include "ymh/policy/permission_policy.hpp"
#include "ymh/session/errors.hpp"
#include "ymh/session/session_persistence.hpp"
#include "ymh/tools/tool_context.hpp"
#include "ymh/transport/protocol.hpp"

namespace {

using namespace ymh;
using ymh_test::TempWorkspace;
using ymh_test::fresh_uuid;
using ymh_test::root_header;

class FakeAgent final : public Agent {
public:
    explicit FakeAgent(SessionId session) : session_(std::move(session)) {}

    AgentId id() const override { return AgentId{"agent-1"}; }
    SessionId session() const override { return session_; }
    AgentStatus status() const noexcept override {
        return state_ == AgentState::Idle ? AgentStatus::Idle : AgentStatus::Running;
    }
    AgentState state() const noexcept override { return state_; }
    bool disposed() const noexcept override { return disposed_; }
    bool hasPendingWork() const noexcept override { return pending_; }

    InboxResult send(Message message) override {
        if (throw_on_send) {
            throw LeaseLost{"not the lease holder for session " + session_.value};
        }
        sent_.push_back(std::move(message));
        return InboxResult::Accepted;
    }
    InboxResult followup(Message) override { return InboxResult::Accepted; }
    InboxResult steer(Message) override { return InboxResult::Accepted; }
    InboxResult inject(ContextMessage) override { return InboxResult::Accepted; }
    void cancel() override {}
    void dispose() override { disposed_ = true; }
    void whenIdle(std::function<void()>) override {}
    void onSettled(std::function<void()>) override {}

    const std::vector<Message>& sent() const noexcept { return sent_; }

    AgentState state_ = AgentState::Idle;
    bool       pending_ = false;
    bool       disposed_ = false;
    bool       throw_on_send = false;

private:
    SessionId           session_;
    std::vector<Message> sent_;
};

std::string first_text(const Message& message) {
    for (const ContentBlock& block : message.content) {
        if (block.kind == ContentBlockKind::Text) {
            return block.text;
        }
    }
    return {};
}

TEST(WatchInterval, ParsesBoundedForms) {
    const auto ten_seconds = parse_watch_interval("10s");
    ASSERT_TRUE(ten_seconds.has_value());
    EXPECT_EQ(*ten_seconds, std::chrono::milliseconds{10 * 1000});

    const auto five_minutes = parse_watch_interval("5m");
    ASSERT_TRUE(five_minutes.has_value());
    EXPECT_EQ(*five_minutes, std::chrono::milliseconds{5 * 60 * 1000});

    const auto one_hour = parse_watch_interval("1h");
    ASSERT_TRUE(one_hour.has_value());
    EXPECT_EQ(*one_hour, std::chrono::milliseconds{60 * 60 * 1000});

    const auto bare = parse_watch_interval("300");
    ASSERT_TRUE(bare.has_value());
    EXPECT_EQ(*bare, std::chrono::milliseconds{300 * 1000});

    const auto upper = parse_watch_interval(" 5M ");
    ASSERT_TRUE(upper.has_value());
    EXPECT_EQ(*upper, std::chrono::milliseconds{5 * 60 * 1000});

    const auto words = parse_watch_interval("5 minutes");
    ASSERT_TRUE(words.has_value());
    EXPECT_EQ(*words, std::chrono::milliseconds{5 * 60 * 1000});

    const auto millis = parse_watch_interval("10000ms");
    ASSERT_TRUE(millis.has_value());
    EXPECT_EQ(*millis, std::chrono::milliseconds{10 * 1000});

    EXPECT_FALSE(parse_watch_interval("9s").has_value());
    EXPECT_FALSE(parse_watch_interval("25h").has_value());
    EXPECT_FALSE(parse_watch_interval("0").has_value());
    EXPECT_FALSE(parse_watch_interval("abc").has_value());
    EXPECT_FALSE(parse_watch_interval("5x").has_value());
}

TEST(WatchInterval, FormatsCompact) {
    EXPECT_EQ(format_watch_interval(std::chrono::seconds{30}), "30s");
    EXPECT_EQ(format_watch_interval(std::chrono::minutes{5}), "5m");
    EXPECT_EQ(format_watch_interval(std::chrono::hours{2}), "2h");
}

TEST(WatchState, SerializesAndParsesRoundTrip) {
    std::vector<WatchSpec> watches{
        WatchSpec{SessionId{"11111111-1111-4111-8111-111111111111"},
                  SessionId{"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"}, std::chrono::minutes{5},
                  "check mchat", "mchat"},
        WatchSpec{SessionId{"22222222-2222-4222-8222-222222222222"},
                  SessionId{"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb"}, std::chrono::hours{1},
                  "check email", "email"},
    };
    const std::string body = serialize_watch_state(watches);
    const auto        parsed = parse_watch_state(body);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), 2U);
    EXPECT_EQ(parsed->at(0).prompt, "check mchat");
    EXPECT_EQ(parsed->at(0).parent.value, "11111111-1111-4111-8111-111111111111");
    EXPECT_EQ(parsed->at(0).session.value, "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa");
    EXPECT_EQ(parsed->at(0).label, "mchat");
    EXPECT_EQ(parsed->at(1).every, std::chrono::hours{1});

    const auto legacy = parse_watch_state(
        R"({"schema":"ymh.watches/1","watches":[{"session":"legacy","every_ms":300000,"prompt":"x"}]})");
    ASSERT_TRUE(legacy.has_value());
    ASSERT_EQ(legacy->size(), 1U);
    EXPECT_EQ(legacy->front().parent.value, "legacy");
    EXPECT_EQ(legacy->front().session.value, "legacy");

    EXPECT_FALSE(parse_watch_state("{}").has_value());
    EXPECT_FALSE(parse_watch_state(
                     R"({"schema":"ymh.watches/1","watches":[{"session":"","every_ms":300000,"prompt":"x"}]})")
                     .has_value());
    EXPECT_FALSE(parse_watch_state(
                     R"({"schema":"ymh.watches/1","watches":[{"session":"s","every_ms":1000,"prompt":"x"}]})")
                     .has_value());
    EXPECT_FALSE(parse_watch_state(
                     R"({"schema":"ymh.watches/1","watches":[{"session":"s","every_ms":300000,"prompt":""}]})")
                     .has_value());
}

TEST(WatchService, PersistsAndRestores) {
    TempWorkspace workspace;
    NullLogger    logger;
    const auto    path = workspace.root / ".ymh" / "watches.json";
    const SessionId session{"33333333-3333-4333-8333-333333333333"};

    {
        WatchService service([](const SessionId&) { return std::shared_ptr<Agent>{}; }, path,
                             logger, false);
        ASSERT_TRUE(service.set(session, std::chrono::minutes{5}, "  check mchat  "));
        EXPECT_TRUE(service.has_watches());
        const std::optional<WatchSpec> stored = service.get(session);
        ASSERT_TRUE(stored.has_value());
        EXPECT_EQ(stored->prompt, "check mchat");
        EXPECT_EQ(stored->every, std::chrono::minutes{5});
        EXPECT_EQ(service.list().size(), 1U);
    }

    {
        WatchService restored([](const SessionId&) { return std::shared_ptr<Agent>{}; }, path,
                             logger, false);
        const std::optional<WatchSpec> stored = restored.get(session);
        ASSERT_TRUE(stored.has_value());
        EXPECT_EQ(stored->prompt, "check mchat");
        EXPECT_TRUE(restored.clear(session));
        EXPECT_FALSE(restored.get(session).has_value());
        EXPECT_FALSE(restored.has_watches());
        EXPECT_FALSE(restored.clear(session));
    }
}

TEST(WatchService, ResumesPersistedSessionsOnRequest) {
    TempWorkspace workspace;
    NullLogger    logger;
    const auto    path = workspace.root / ".ymh" / "watches.json";
    const SessionId session{"66666666-6666-4666-8666-666666666666"};
    {
        WatchService writer([](const SessionId&) { return std::shared_ptr<Agent>{}; }, path,
                            logger, false);
        ASSERT_TRUE(writer.set(session, std::chrono::minutes{5}, "check mchat"));
    }

    bool resumed = false;
    WatchService restored(
        [](const SessionId&) { return std::shared_ptr<Agent>{}; }, WatchService::Create{},
        [&resumed](const SessionId& id) {
            EXPECT_EQ(id.value, "66666666-6666-4666-8666-666666666666");
            resumed = true;
        },
        path, logger, false);
    EXPECT_FALSE(resumed);
    restored.resume_persisted();
    EXPECT_TRUE(resumed);
    EXPECT_TRUE(restored.get(session).has_value());
}

TEST(WatchService, CreatesAndUsesADedicatedMonitor) {
    TempWorkspace workspace;
    NullLogger    logger;
    const SessionId parent{"77777777-7777-4777-8777-777777777777"};
    const SessionId monitor{"88888888-8888-4888-8888-888888888888"};
    auto            agent = std::make_shared<FakeAgent>(monitor);
    bool            created = false;

    WatchService service(
        [agent, monitor](const SessionId& id) -> std::shared_ptr<Agent> {
            return id.value == monitor.value ? std::static_pointer_cast<Agent>(agent)
                                             : std::shared_ptr<Agent>{};
        },
        [&created, monitor](const SessionId& p, std::string_view label) {
            EXPECT_EQ(p.value, "77777777-7777-4777-8777-777777777777");
            EXPECT_EQ(label, "mchat");
            created = true;
            return std::optional<SessionId>{monitor};
        },
        WatchService::Resume{}, workspace.root / ".ymh" / "watches.json", logger, false);

    ASSERT_TRUE(service.set(parent, std::chrono::seconds{10}, "check mchat", "mchat"));
    EXPECT_TRUE(created);
    const std::optional<WatchSpec> spec = service.get(parent);
    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->parent.value, parent.value);
    EXPECT_EQ(spec->session.value, monitor.value);
    EXPECT_EQ(spec->label, "mchat");

    service.tick(std::chrono::steady_clock::now() + std::chrono::seconds{11});
    ASSERT_EQ(agent->sent().size(), 1U);
    EXPECT_NE(first_text(agent->sent().front()).find("check mchat"), std::string::npos);
}

TEST(WatchService, UpgradesLegacyInSessionWatch) {
    TempWorkspace workspace;
    NullLogger    logger;
    const auto    path = workspace.root / ".ymh" / "watches.json";
    const SessionId parent{"99999999-9999-4999-8999-999999999999"};
    const SessionId monitor{"aaaaaaaa-9999-4aaa-8aaa-aaaaaaaaaaaa"};

    {
        WatchService legacy([](const SessionId&) { return std::shared_ptr<Agent>{}; }, path,
                            logger, false);
        ASSERT_TRUE(legacy.set(parent, std::chrono::minutes{5}, "check mchat"));
        ASSERT_TRUE(legacy.get(parent).has_value());
        EXPECT_EQ(legacy.get(parent)->session.value, parent.value);
    }

    bool created = false;
    WatchService upgraded(
        [](const SessionId&) { return std::shared_ptr<Agent>{}; },
        [&created, monitor](const SessionId&, std::string_view) {
            created = true;
            return std::optional<SessionId>{monitor};
        },
        WatchService::Resume{}, path, logger, false);
    ASSERT_TRUE(upgraded.set(parent, std::chrono::minutes{5}, "check mchat", "mchat"));
    EXPECT_TRUE(created);
    const std::optional<WatchSpec> spec = upgraded.get(parent);
    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->session.value, monitor.value);
}

TEST(WatchService, MigratesLegacyWatchOnStartup) {
    TempWorkspace workspace;
    NullLogger    logger;
    const auto    path = workspace.root / ".ymh" / "watches.json";
    const SessionId parent{"bbbbbbbb-9999-4bbb-8bbb-bbbbbbbbbbbb"};
    const SessionId monitor{"cccccccc-9999-4ccc-8ccc-cccccccccccc"};

    {
        WatchService legacy([](const SessionId&) { return std::shared_ptr<Agent>{}; }, path,
                            logger, false);
        ASSERT_TRUE(legacy.set(parent, std::chrono::minutes{5}, "check mchat"));
    }

    bool created = false;
    std::vector<std::string> resumed;
    WatchService service(
        [](const SessionId&) { return std::shared_ptr<Agent>{}; },
        [&created, monitor](const SessionId&, std::string_view) {
            created = true;
            return std::optional<SessionId>{monitor};
        },
        [&resumed](const SessionId& id) { resumed.push_back(id.value); }, path, logger, false);
    service.resume_persisted();
    EXPECT_TRUE(created);
    const std::optional<WatchSpec> spec = service.get(parent);
    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->session.value, monitor.value);
    EXPECT_NE(std::find(resumed.begin(), resumed.end(), parent.value), resumed.end());
    EXPECT_NE(std::find(resumed.begin(), resumed.end(), monitor.value), resumed.end());
}

TEST(WatchService, ResumesAndFiresTheFirstCheckImmediately) {
    TempWorkspace workspace;
    NullLogger    logger;
    const auto    path = workspace.root / ".ymh" / "watches.json";
    const SessionId parent{"eeeeeeee-9999-4eee-8eee-eeeeeeeeeeee"};
    const SessionId monitor{"ffffffff-9999-4fff-8fff-ffffffffffff"};

    {
        WatchService legacy([](const SessionId&) { return std::shared_ptr<Agent>{}; }, path,
                            logger, false);
        ASSERT_TRUE(legacy.set(parent, std::chrono::minutes{5}, "check mchat"));
    }

    auto         agent = std::make_shared<FakeAgent>(monitor);
    WatchService restored(
        [agent, monitor](const SessionId& id) -> std::shared_ptr<Agent> {
            return id.value == monitor.value ? std::static_pointer_cast<Agent>(agent)
                                             : std::shared_ptr<Agent>{};
        },
        [monitor](const SessionId&, std::string_view) {
            return std::optional<SessionId>{monitor};
        },
        [](const SessionId&) {}, path, logger, false);
    restored.resume_persisted();
    EXPECT_TRUE(restored.get(parent).has_value());
    EXPECT_EQ(restored.get(parent)->session.value, monitor.value);

    // resume_persisted made the first tick due immediately; no interval wait.
    restored.tick(std::chrono::steady_clock::now());
    ASSERT_EQ(agent->sent().size(), 1U);
    EXPECT_NE(first_text(agent->sent().front()).find("check mchat"), std::string::npos);
}

TEST(WatchService, FiresOnlyWhenTheAgentIsIdle) {
    TempWorkspace workspace;
    NullLogger    logger;
    const SessionId session{"44444444-4444-4444-8444-444444444444"};
    auto            agent = std::make_shared<FakeAgent>(session);
    WatchService    service(
        [agent](const SessionId& id) {
            return id.value == agent->session().value ? std::static_pointer_cast<Agent>(agent)
                                                      : std::shared_ptr<Agent>{};
        },
        workspace.root / ".ymh" / "watches.json", logger, false);

    ASSERT_TRUE(service.set(session, std::chrono::seconds{10}, "check mchat"));
    const auto base = std::chrono::steady_clock::now();
    service.tick(base + std::chrono::seconds{11});
    ASSERT_EQ(agent->sent().size(), 1U);
    EXPECT_NE(first_text(agent->sent().front()).find("check mchat"), std::string::npos);
    EXPECT_NE(first_text(agent->sent().front()).find("notify"), std::string::npos);
    ASSERT_TRUE(agent->sent().front().source.has_value());
    EXPECT_EQ(agent->sent().front().source->plugin, "watch");

    // Not due again until the next interval.
    service.tick(base + std::chrono::seconds{12});
    EXPECT_EQ(agent->sent().size(), 1U);

    // Busy: the due tick is skipped and rescheduled, not queued.
    agent->state_ = AgentState::Thinking;
    service.tick(base + std::chrono::seconds{22});
    EXPECT_EQ(agent->sent().size(), 1U);

    agent->state_ = AgentState::Idle;
    service.tick(base + std::chrono::seconds{33});
    EXPECT_EQ(agent->sent().size(), 2U);
}

TEST(WatchService, RecoversAfterAMonitorTurnFailed) {
    TempWorkspace workspace;
    NullLogger    logger;
    const SessionId session{"46464646-4646-4646-8646-464646464646"};
    auto            agent = std::make_shared<FakeAgent>(session);
    WatchService    service(
        [agent](const SessionId& id) {
            return id.value == agent->session().value ? std::static_pointer_cast<Agent>(agent)
                                                      : std::shared_ptr<Agent>{};
        },
        workspace.root / ".ymh" / "watches.json", logger, false);

    ASSERT_TRUE(service.set(session, std::chrono::seconds{10}, "check mchat"));
    // A failed turn leaves the agent terminal; the next tick must still enqueue.
    agent->state_ = AgentState::Error;
    service.tick(std::chrono::steady_clock::now() + std::chrono::seconds{11});
    ASSERT_EQ(agent->sent().size(), 1U);
    EXPECT_NE(first_text(agent->sent().front()).find("check mchat"), std::string::npos);
}

TEST(WatchService, FireSurvivesALeaseLostAppend) {
    TempWorkspace workspace;
    NullLogger    logger;
    const SessionId session{"45454545-4545-4545-8545-454545454545"};
    auto            agent = std::make_shared<FakeAgent>(session);
    agent->throw_on_send  = true;
    WatchService service(
        [agent](const SessionId& id) {
            return id.value == agent->session().value ? std::static_pointer_cast<Agent>(agent)
                                                      : std::shared_ptr<Agent>{};
        },
        workspace.root / ".ymh" / "watches.json", logger, false);

    ASSERT_TRUE(service.set(session, std::chrono::seconds{10}, "check mchat"));
    // A lost lease from the worker must be contained, not terminate the daemon.
    EXPECT_NO_THROW(service.tick(std::chrono::steady_clock::now() +
                                 std::chrono::seconds{11}));
    EXPECT_TRUE(agent->sent().empty());
}

class WatchToolTest : public ::testing::Test {
protected:
    WatchToolTest()
        : store_(SessionPersistence::open(workspace_.persistence())),
          header_(root_header(workspace_.root, fresh_uuid())),
          service_(
              [](const SessionId&) { return std::shared_ptr<Agent>{}; },
              [this](const SessionId&, std::string_view) {
                  return std::optional<SessionId>{monitor_};
              },
              WatchService::Resume{}, workspace_.root / ".ymh" / "watches.json", logger_,
              false),
          tool_(make_watch_tool(service_)) {
        store_->create(header_);
        if (!store_->acquireLease(header_.id)) {
            throw std::runtime_error("watch test: cannot acquire session lease");
        }
        session_ = std::make_unique<Session>(header_, *store_, bus_);
    }

    ToolResult run_tool(nlohmann::json arguments) {
        ToolContext context(environment_, *session_, logger_, CancellationToken{}, governor_,
                            output_, permission_, ToolCallId{"call-1"}, TurnId{1}, StepId{1},
                            std::nullopt);
        return tool_->execute(context, ToolArguments{std::move(arguments)}).get();
    }

    TempWorkspace                       workspace_;
    std::unique_ptr<SessionPersistence> store_;
    SessionHeader                       header_;
    EventBus                            bus_;
    std::unique_ptr<Session>            session_;
    LocalEnvironment                    environment_{workspace_.root};
    NullLogger                          logger_;
    ResourceGovernor                    governor_;
    StaticPermissionHandle              permission_{payload::PermissionDecisionKind::Allow};
    CallOutputSink                      output_{1u << 20, nullptr};
    SessionId                           monitor_{"dddddddd-dddd-4ddd-8ddd-dddddddddddd"};
    WatchService                        service_;
    std::unique_ptr<Tool>               tool_;
};

TEST_F(WatchToolTest, RegistersAndStops) {
    const ToolResult started =
        run_tool(nlohmann::json{{"every", "5m"}, {"prompt", "check mchat"}});
    EXPECT_EQ(started.outcome, payload::ToolOutcome::Ok);
    EXPECT_NE(started.output.find("5m"), std::string::npos);

    const std::optional<WatchSpec> stored = service_.get(header_.id);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->session.value, monitor_.value);
    EXPECT_EQ(stored->every, std::chrono::minutes{5});
    EXPECT_EQ(stored->prompt, "check mchat");

    const ToolResult stopped = run_tool(nlohmann::json{{"stop", true}});
    EXPECT_EQ(stopped.outcome, payload::ToolOutcome::Ok);
    EXPECT_FALSE(service_.get(header_.id).has_value());
}

TEST_F(WatchToolTest, RejectsAnInvalidInterval) {
    EXPECT_THROW(run_tool(nlohmann::json{{"every", "1s"}, {"prompt", "check"}}), ToolError);
    EXPECT_TRUE(service_.list().empty());
}

TEST(WatchTool, SchemaIsANonDestructiveControl) {
    TempWorkspace workspace;
    NullLogger    logger;
    WatchService  service([](const SessionId&) { return std::shared_ptr<Agent>{}; },
                          workspace.root / ".ymh" / "watches.json", logger, false);
    const std::unique_ptr<Tool> tool = make_watch_tool(service);
    const ToolSchema            schema = tool->schema();
    EXPECT_EQ(schema.name.value, "watch");
    EXPECT_FALSE(schema.destructive);
    ASSERT_TRUE(schema.input_schema.contains("properties"));
    EXPECT_TRUE(schema.input_schema["properties"].contains("every"));
    EXPECT_TRUE(schema.input_schema["properties"].contains("prompt"));
    EXPECT_TRUE(schema.input_schema["properties"].contains("label"));
    EXPECT_TRUE(schema.input_schema["properties"].contains("stop"));
}

TEST(WatchNotification, HostNoticeWireRoundTrip) {
    EXPECT_EQ(protocol::wire_name(protocol::HostNoticeKind::Notification), "notification");
    protocol::HostNotice notice;
    notice.kind      = protocol::HostNoticeKind::Notification;
    notice.workspace = protocol::WorkspaceId{"workspace-1"};
    notice.session   = SessionId{"55555555-5555-4555-8555-555555555555"};
    notice.detail    = "3 new mChat mentions";

    const nlohmann::json json = notice;
    EXPECT_EQ(json.at("kind"), "notification");
    protocol::HostNotice decoded;
    protocol::from_json(json, decoded);
    EXPECT_EQ(decoded.kind, protocol::HostNoticeKind::Notification);
    EXPECT_EQ(decoded.detail, "3 new mChat mentions");
    ASSERT_TRUE(decoded.session.has_value());
    EXPECT_EQ(decoded.session->value, notice.session->value);
}

} // namespace
