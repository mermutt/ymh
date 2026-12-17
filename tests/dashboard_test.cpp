// The Ctrl+S / ArrowLeft dashboard is ymh's Claude Code-style agent view. This
// drives the real key handlers through the additive `SupervisorHarness` seam:
// Ctrl+D must arm on the first press, confirm on the second, and stop the
// selected row's daemon. Stored sessions remain available to /resume.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <ftxui/component/event.hpp>
#include <nlohmann/json.hpp>

#include "test_support.hpp"

#include "ymh/registry/registry.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/transport/protocol.hpp"
#include "ymh/ui/session_catalog.hpp"
#include "ymh/ui/supervisor_harness.hpp"
#include "ymh/ui/ui_model.hpp"

namespace {

using namespace ymh;
using namespace ymh::ui;
using namespace std::chrono_literals;

class TempDir {
public:
    TempDir() {
        static std::uint64_t counter = 0;
        const std::int64_t   stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("ymh-dashboard-" + std::to_string(stamp) + "-" +
                 std::to_string(++counter));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

AttachIdentity test_identity() {
    return AttachIdentity{protocol::ClientInstanceId{"dashboard-ui"},
                          protocol::ClientRole::Supervisor};
}

RegistryConfig registry_config(const std::filesystem::path& root) {
    RegistryConfig config;
    config.db_path             = root / ".state" / "ymh" / "registry.db";
    config.lock_path           = root / ".state" / "ymh" / "registry.lock";
    config.workspace_roots     = {};
    config.lock_retry_budget   = 200ms;
    config.lock_retry_interval = 5ms;
    return config;
}

SupervisorWorkspace spec_for(const WorkspaceRecord& record, std::string boot_id) {
    SupervisorWorkspace spec;
    spec.id          = record.id;
    spec.cwd         = record.canonicalPath.string();
    spec.title       = record.displayTitle;
    spec.socket_path = (record.canonicalPath / ".ymh" / "host.sock").string();
    spec.boot_id     = std::move(boot_id);
    return spec;
}

WorkspaceModel live_workspace(const WorkspaceId& id, const std::string& title) {
    WorkspaceModel workspace;
    workspace.id           = id;
    workspace.title        = title;
    workspace.cwd          = "/" + id.value;
    workspace.daemonStatus = DaemonStatus::Attached;
    workspace.live         = true;
    return workspace;
}

SessionCell cell(const SessionId& id) {
    SessionCell session;
    session.id = id;
    return session;
}

SessionHistoryEntry entry(const SessionId& id) {
    SessionHistoryEntry record;
    record.id        = id;
    record.title     = id.value;
    record.kind      = "root";
    record.model     = "m";
    record.updatedAt = 1;
    return record;
}

WorkspaceHistory history(const WorkspaceId& workspace, const std::vector<SessionId>& sessions) {
    WorkspaceHistory record;
    record.id            = workspace;
    record.title         = workspace.value;
    record.canonicalPath = "/" + workspace.value;
    record.live          = true;
    for (const SessionId& session : sessions) {
        record.sessions.push_back(entry(session));
    }
    return record;
}

void seed_loaded_catalog(UiModel& model, std::vector<WorkspaceHistory> histories) {
    model.catalog.workspaces = std::move(histories);
    model.catalog.loaded     = true;
    model.catalog.generation = 1;
}

void drain_fully(SupervisorHarness& harness, int times = 4) {
    for (int index = 0; index < times; ++index) {
        harness.drain_actions();
    }
}

// A live workspace with two sessions, backed by a stopped-but-attached
// connection so the dashboard paths run without a real daemon.
struct DashboardFixture {
    explicit DashboardFixture(const std::string& name, bool activate = true,
                              nlohmann::json session_list = nlohmann::json::array())
        : previous_home(std::getenv("HOME") == nullptr ? std::string{} : std::getenv("HOME")),
          root(), registry(WorkspaceRegistry::open(registry_config(root.path()))) {
        const std::filesystem::path home = root.path() / "home";
        std::filesystem::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
        std::filesystem::create_directories(root.path() / "ws");
        row       = registry->registerWorkspace(root.path() / "ws", name);
        workspace = row.id;

        SupervisorRunOptions options;
        options.registry = registry.get();
        options.identity = test_identity();
        harness          = make_supervisor_harness(std::move(options));

        WorkspaceModel model = live_workspace(workspace, name);
        model.cwd            = (root.path() / "ws").string();
        model.sessions.push_back(cell(kS1));
        model.sessions.push_back(cell(kS2));
        {
            std::ofstream file(root.path() / "ws" / "alpha.txt");
            file << "alpha\n";
        }
        harness->seed_active_workspace(model);
        if (activate) {
            harness->activate_session(workspace, kS1);
        }

        harness->on_scan({spec_for(row, "boot-a")});
        drain_fully(*harness);
        harness->drop_connection(workspace);
        harness->install_session_list_reply(std::move(session_list), 0);
        harness->on_link_state(workspace, SupervisorLinkState::Attached, "test");
        drain_fully(*harness);

        seed_loaded_catalog(harness->mutable_model(), {history(workspace, {kS1, kS2})});
    }

    static const SessionId kS1;
    static const SessionId kS2;

    ~DashboardFixture() {
        if (previous_home.empty()) {
            ::unsetenv("HOME");
        } else {
            ::setenv("HOME", previous_home.c_str(), 1);
        }
    }

    std::string                        previous_home;
    TempDir                            root;
    std::unique_ptr<WorkspaceRegistry> registry;
    WorkspaceRecord                    row;
    WorkspaceId                        workspace;
    std::unique_ptr<SupervisorHarness> harness;
};

const SessionId DashboardFixture::kS1{"s1"};
const SessionId DashboardFixture::kS2{"s2"};

TEST(Dashboard, CtrlSOpensAndCtrlDArmsDaemonStopOnFirstPress) {
    DashboardFixture fixture("ymh-dashboard-arm");

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlS));
    drain_fully(*fixture.harness);
    ASSERT_EQ(fixture.harness->model().mode, UiMode::Dashboard);
    ASSERT_EQ(fixture.harness->model().dashboard.rows.size(), 2U);
    EXPECT_EQ(fixture.harness->model().dashboard.rows[0].session, DashboardFixture::kS1);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlD));
    EXPECT_EQ(fixture.harness->model().dashboard.stop_arm, EscArm::Armed);
    ASSERT_TRUE(fixture.harness->model().dashboard.stop_target.has_value());
    EXPECT_EQ(*fixture.harness->model().dashboard.stop_target->session,
              DashboardFixture::kS1);
    EXPECT_EQ(fixture.harness->submitted_count("host.shutdown"), 0U);
    EXPECT_EQ(fixture.harness->submitted_count("session.delete"), 0U);

    // A cursor move disarms, exactly like the /resume popup.
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::ArrowDown));
    EXPECT_EQ(fixture.harness->model().dashboard.stop_arm, EscArm::Disarmed);
    EXPECT_FALSE(fixture.harness->model().dashboard.stop_target.has_value());
    drain_fully(*fixture.harness);
    EXPECT_EQ(fixture.harness->submitted_count("host.shutdown"), 0U);
}

TEST(Dashboard, CtrlDConfirmsAndStopsTheDaemonWithoutDeletingSessions) {
    DashboardFixture fixture("ymh-dashboard-stop");
    fixture.harness->install_method_reply(std::string(protocol::method::kHostShutdown),
                                          nlohmann::json::object(), 0);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlS));
    drain_fully(*fixture.harness);
    ASSERT_EQ(fixture.harness->model().mode, UiMode::Dashboard);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlD));
    ASSERT_EQ(fixture.harness->model().dashboard.stop_arm, EscArm::Armed);
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlD));
    drain_fully(*fixture.harness);

    EXPECT_EQ(fixture.harness->model().dashboard.stop_arm, EscArm::Disarmed);
    EXPECT_EQ(fixture.harness->submitted_count("host.shutdown"), 1U);
    EXPECT_EQ(fixture.harness->submitted_count("session.delete"), 0U);
    const std::optional<nlohmann::json> params =
        fixture.harness->last_submitted_params(std::string(protocol::method::kHostShutdown));
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params->at("reason").get<std::string>(), "daemon_stop");
    // The session rows are untouched; a daemon stop is not a session delete.
    EXPECT_EQ(fixture.harness->model().dashboard.rows.size(), 2U);
}

TEST(Dashboard, CtrlDDeletesAStoredSessionWhenTheDaemonIsStopped) {
    DashboardFixture fixture("ymh-dashboard-delete-stopped");
    const std::filesystem::path ws = fixture.root.path() / "ws";
    const SessionId             session{ymh_test::fresh_uuid()};

    {
        PersistenceConfig config;
        config.workspace_root = ws;
        config.db_path        = ws / ".ymh" / "sessions.db";
        config.lock_path      = ws / ".ymh" / "daemon.lock";
        config.boot_id        = BootId{"dashboard-delete"};
        auto store            = SessionPersistence::open(config);
        store->create(ymh_test::root_header(ws, session.value));
    }

    // Ctrl+D stopped the daemon (or it never started); the stored session must
    // still be deletable from /resume.
    WorkspaceModel* workspace = fixture.harness->mutable_model().activeWorkspace();
    ASSERT_NE(workspace, nullptr);
    workspace->live         = false;
    workspace->daemonStatus = DaemonStatus::NotRunning;

    WorkspaceHistory stored = history(fixture.workspace, {session});
    stored.live             = false;
    seed_loaded_catalog(fixture.harness->mutable_model(), {stored});

    ASSERT_TRUE(fixture.harness->dispatch_command_line("/resume"));
    drain_fully(*fixture.harness);
    ASSERT_EQ(fixture.harness->model().mode, UiMode::Switcher);
    ASSERT_EQ(fixture.harness->model().switcher.source, SwitcherSource::History);

    SwitcherCursor cursor;
    cursor.workspace = fixture.workspace;
    cursor.session   = session;
    fixture.harness->mutable_model().switcher.cursor = cursor;

    ASSERT_TRUE(fixture.harness->dispatch_key("ctrl-d"));
    ASSERT_TRUE(fixture.harness->dispatch_key("ctrl-d"));
    drain_fully(*fixture.harness);

    EXPECT_FALSE(std::filesystem::exists(ws / ".ymh" / "sessions" / session.value));
    EXPECT_TRUE(fixture.harness->model().session(session) == nullptr);
    EXPECT_EQ(fixture.harness->submitted_count("session.delete"), 0U);
}

TEST(Dashboard, LaunchJoinsUserSessionNotAnInternalWatchMonitor) {
    nlohmann::json live = nlohmann::json::array();
    live.push_back({{"id", "monitor"},
                    {"ordinal", 9},
                    {"archived", false},
                    {"title", "watch: mchat"},
                    {"kind", "root"},
                    {"updated_at_ms", 900},
                    {"live", true},
                    {"internal", true}});
    live.push_back({{"id", "user"},
                    {"ordinal", 1},
                    {"archived", false},
                    {"title", "tui"},
                    {"kind", "root"},
                    {"updated_at_ms", 100},
                    {"live", true},
                    {"internal", false}});
    DashboardFixture fixture("ymh-dashboard-internal-join", /*activate=*/false,
                             std::move(live));

    WorkspaceModel* workspace = fixture.harness->mutable_model().activeWorkspace();
    ASSERT_NE(workspace, nullptr);
    EXPECT_EQ(workspace->activeSessionId(), SessionId{"user"});
    EXPECT_EQ(fixture.harness->submitted_count("session.create"), 0U);
}

TEST(Dashboard, LaunchCreatesFreshSessionWhenOnlyAnInternalMonitorIsLive) {
    nlohmann::json live = nlohmann::json::array();
    live.push_back({{"id", "monitor"},
                    {"ordinal", 9},
                    {"archived", false},
                    {"title", "watch: mchat"},
                    {"kind", "root"},
                    {"updated_at_ms", 900},
                    {"live", true},
                    {"internal", true}});
    DashboardFixture fixture("ymh-dashboard-internal-only", /*activate=*/false,
                             std::move(live));

    WorkspaceModel* workspace = fixture.harness->mutable_model().activeWorkspace();
    ASSERT_NE(workspace, nullptr);
    EXPECT_TRUE(workspace->activeSessionId().value.empty());
    EXPECT_EQ(fixture.harness->submitted_count("session.create"), 1U);
}

TEST(Dashboard, ExportReadsTheGlobalProjectStore) {
    DashboardFixture fixture("ymh-dashboard-export");
    const std::filesystem::path root = fixture.root.path() / "ws";

    const ProjectRecord project = resolve_project(root, "export-project");
    {
        std::error_code error;
        std::filesystem::create_directories(project_sessions_root(project.id), error);
        ASSERT_FALSE(error);
    }
    const SessionStorePaths paths = locate_session_store(root);
    ASSERT_TRUE(paths.global);
    EXPECT_EQ(paths.sessions_dir, project_sessions_root(project.id));

    SessionHeader header = ymh_test::root_header(root, ymh_test::fresh_uuid());
    header.title         = "export test";
    header.model         = "fake-model";
    const SessionId session = header.id;
    {
        PersistenceConfig config;
        config.workspace_root  = root;
        config.db_path         = paths.db_path;
        config.lock_path       = paths.lock_path;
        config.store_lock_path = paths.store_lock_path;
        config.boot_id         = BootId{"export-test"};
        auto store             = SessionPersistence::open(config);
        store->create(header);
        store->append(session, ymh_test::event_for(session.value, EventType::SessionStarted,
                                                   ymh_test::started_payload()));
        store->append(
            session,
            ymh_test::event_for(session.value, EventType::UserMessage,
                                nlohmann::json{
                                    {"id", "message-1"},
                                    {"content", nlohmann::json::array({{{"kind", "text"},
                                                                        {"text", "hello export"}}})}}));
    }

    fixture.harness->activate_session(fixture.workspace, session);
    ASSERT_TRUE(fixture.harness->dispatch_command_line("/export"));

    const SessionUiState* state = fixture.harness->model().session(session);
    ASSERT_NE(state, nullptr);
    ASSERT_FALSE(state->conversation.entries.empty());
    const ConversationEntry& notice = state->conversation.entries.back();
    EXPECT_EQ(notice.role, ConversationRole::System);
    EXPECT_NE(notice.text.find("exported session to"), std::string::npos) << notice.text;

    std::filesystem::path exported;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        if (entry.path().extension() == ".md") {
            exported = entry.path();
        }
    }
    ASSERT_FALSE(exported.empty());
    std::ifstream     input{exported, std::ios::binary};
    const std::string body{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
    EXPECT_NE(body.find("# export test"), std::string::npos);
    EXPECT_NE(body.find("hello export"), std::string::npos);
}

TEST(ResumePicker, TypeToSearchFiltersStoredSessions) {
    DashboardFixture fixture("ymh-resume-filter");
    ASSERT_TRUE(fixture.harness->dispatch_command_line("/resume"));
    drain_fully(*fixture.harness);
    ASSERT_EQ(fixture.harness->model().mode, UiMode::Switcher);
    ASSERT_EQ(fixture.harness->model().switcher.source, SwitcherSource::History);

    ASSERT_TRUE(fixture.harness->dispatch_key("2"));
    drain_fully(*fixture.harness);
    ASSERT_TRUE(fixture.harness->model().switcher.filter.has_value());
    EXPECT_EQ(*fixture.harness->model().switcher.filter, "2");
    ASSERT_EQ(fixture.harness->model().switcher.workspaces.size(), 1U);
    ASSERT_EQ(fixture.harness->model().switcher.workspaces[0].sessions.size(), 1U);
    EXPECT_EQ(fixture.harness->model().switcher.workspaces[0].sessions[0].id,
              DashboardFixture::kS2);

    ASSERT_TRUE(fixture.harness->dispatch_key("escape"));
    EXPECT_FALSE(fixture.harness->model().switcher.filter.has_value());
    EXPECT_EQ(fixture.harness->model().mode, UiMode::Switcher);
}

TEST(Dashboard, ExplicitDaemonStopSuppressesWatchedAutoRespawn) {
    DashboardFixture fixture("ymh-dashboard-stop-watch");
    {
        std::filesystem::create_directories(fixture.root.path() / "ws" / ".ymh");
        std::ofstream watch{fixture.root.path() / "ws" / ".ymh" / "watches.json",
                            std::ios::binary | std::ios::trunc};
        watch << R"({"schema":"ymh.watches/1","watches":[{"parent":"s1","session":"s2","every_ms":60000,"prompt":"check","label":""}]})";
    }
    fixture.harness->install_method_reply(std::string(protocol::method::kHostShutdown),
                                          nlohmann::json::object(), 0);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlS));
    drain_fully(*fixture.harness);
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlD));
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlD));
    drain_fully(*fixture.harness);

    const std::size_t before = fixture.harness->ensure_call_count(fixture.workspace);
    fixture.harness->on_link_state(fixture.workspace, SupervisorLinkState::Dead, "stopped");
    drain_fully(*fixture.harness);
    EXPECT_EQ(fixture.harness->ensure_call_count(fixture.workspace), before);
}

TEST(Dashboard, StoppedActiveWorkspaceIsNotReplacedByAnotherProject) {
    DashboardFixture fixture("ymh-dashboard-stopped-active");
    std::filesystem::create_directories(fixture.root.path() / "ws2");
    const WorkspaceRecord other =
        fixture.registry->registerWorkspace(fixture.root.path() / "ws2", "other");
    fixture.harness->seed_workspace(live_workspace(other.id, "other"));

    fixture.harness->evict_dead_workspaces({other.id});
    drain_fully(*fixture.harness);

    const UiModel& model = fixture.harness->model();
    EXPECT_TRUE(model.activeWorkspaceId.value.empty());
    ASSERT_TRUE(model.stoppedWorkspace.has_value());
    EXPECT_EQ(model.stoppedWorkspace->id, fixture.workspace);
    EXPECT_EQ(model.stoppedWorkspace->session, DashboardFixture::kS1);
    ASSERT_FALSE(model.notices.empty());
    EXPECT_NE(model.notices.back().text.find("press Enter to restart it"), std::string::npos);
    // The unrelated project must not acquire a session or focus.
    EXPECT_TRUE(model.workspaces.at(other.id).activeSessionId().value.empty());

    const std::size_t before = fixture.harness->ensure_call_count(fixture.workspace);
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::Return));
    drain_fully(*fixture.harness);
    EXPECT_EQ(fixture.harness->model().activeWorkspaceId, fixture.workspace);
    EXPECT_FALSE(fixture.harness->model().stoppedWorkspace.has_value());
    EXPECT_GT(fixture.harness->ensure_call_count(fixture.workspace), before);
}

TEST(Dashboard, TypeToSearchFiltersAndEscClears) {
    DashboardFixture fixture("ymh-dashboard-filter");

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlS));
    drain_fully(*fixture.harness);
    ASSERT_EQ(fixture.harness->model().dashboard.rows.size(), 2U);

    ASSERT_TRUE(fixture.harness->dispatch_key("2"));
    drain_fully(*fixture.harness);
    ASSERT_TRUE(fixture.harness->model().switcher.filter.has_value());
    EXPECT_EQ(*fixture.harness->model().switcher.filter, "2");
    ASSERT_EQ(fixture.harness->model().dashboard.rows.size(), 1U);
    EXPECT_EQ(fixture.harness->model().dashboard.rows[0].session, DashboardFixture::kS2);

    ASSERT_TRUE(fixture.harness->dispatch_key("escape"));
    drain_fully(*fixture.harness);
    EXPECT_FALSE(fixture.harness->model().switcher.filter.has_value());
    EXPECT_EQ(fixture.harness->model().mode, UiMode::Dashboard);
    EXPECT_EQ(fixture.harness->model().dashboard.rows.size(), 2U);

    ASSERT_TRUE(fixture.harness->dispatch_key("escape"));
    EXPECT_EQ(fixture.harness->model().mode, UiMode::Conversation);
}

TEST(Dashboard, ShiftTabCyclesPermissionMode) {
    DashboardFixture fixture("ymh-dashboard-permissions");
    fixture.harness->install_method_reply(
        std::string(protocol::method::kSessionSetMode),
        nlohmann::json{{"active", true}, {"pending", false}}, 0);
    fixture.harness->install_method_reply(
        std::string(protocol::method::kSandboxSet),
        nlohmann::json{{"mode", "workspace-write"}, {"policy", "ask"}}, 0);

    SessionUiState* state = fixture.harness->mutable_model().session(DashboardFixture::kS1);
    ASSERT_NE(state, nullptr);

    ASSERT_TRUE(fixture.harness->dispatch_key("tab-reverse"));
    drain_fully(*fixture.harness);
    EXPECT_TRUE(state->status.plan_active);
    EXPECT_EQ(state->status.sandbox_mode, "workspace-write");
    ASSERT_TRUE(fixture.harness->last_submitted_params(
                    std::string(protocol::method::kSessionSetMode))
                    .has_value());
    EXPECT_TRUE(fixture.harness->last_submitted_params(
                    std::string(protocol::method::kSessionSetMode))
                    ->at("active")
                    .get<bool>());

    fixture.harness->install_method_reply(
        std::string(protocol::method::kSandboxSet),
        nlohmann::json{{"mode", "read-only"}, {"policy", "ask"}}, 0);
    fixture.harness->install_method_reply(
        std::string(protocol::method::kSessionSetMode),
        nlohmann::json{{"active", false}, {"pending", false}}, 0);
    ASSERT_TRUE(fixture.harness->dispatch_key("tab-reverse"));
    drain_fully(*fixture.harness);
    EXPECT_FALSE(state->status.plan_active);
    EXPECT_EQ(state->status.sandbox_mode, "read-only");
    ASSERT_TRUE(fixture.harness->last_submitted_params(
                    std::string(protocol::method::kSandboxSet))
                    .has_value());
    EXPECT_EQ(fixture.harness->last_submitted_params(
                  std::string(protocol::method::kSandboxSet))
                  ->at("mode")
                  .get<std::string>(),
              "read-only");
}

TEST(Dashboard, DoubleEscOpensRewind) {
    DashboardFixture fixture("ymh-dashboard-rewind");
    protocol::RewindTargets targets;
    targets.view_length = 10;
    protocol::RewindTarget target;
    target.session       = DashboardFixture::kS1;
    target.turn          = 1;
    target.boundary_index = 2;
    target.started_at_ms = 1;
    target.prompt        = "hello";
    targets.targets.push_back(target);
    fixture.harness->install_method_reply(
        std::string(protocol::method::kSessionRewindTargets),
        nlohmann::json(targets), 0);

    ASSERT_TRUE(fixture.harness->dispatch_key("escape"));
    EXPECT_EQ(fixture.harness->model().sessions.at(DashboardFixture::kS1).esc_arm,
              EscArm::Armed);

    ASSERT_TRUE(fixture.harness->dispatch_key("escape"));
    drain_fully(*fixture.harness);
    EXPECT_EQ(fixture.harness->model().mode, UiMode::Rewind);
}

TEST(Dashboard, AtMentionCompletesWorkspacePaths) {
    DashboardFixture fixture("ymh-dashboard-mentions");
    ASSERT_TRUE(fixture.harness->dispatch_key("@"));
    ASSERT_TRUE(fixture.harness->dispatch_key("a"));
    SessionUiState* state = fixture.harness->mutable_model().session(DashboardFixture::kS1);
    ASSERT_NE(state, nullptr);
    ASSERT_FALSE(state->mention_hints.empty());
    EXPECT_EQ(state->mention_hints.front().path, "alpha.txt");

    ASSERT_TRUE(fixture.harness->dispatch_key("tab"));
    EXPECT_EQ(state->input.draft, "@alpha.txt");
    EXPECT_TRUE(state->mention_hints.empty());
}

TEST(Dashboard, ShellModeRunsAndSubmitsOutputToTheAgent) {
    DashboardFixture fixture("ymh-dashboard-shell");
    fixture.harness->install_method_reply(std::string(protocol::method::kAgentPrompt),
                                          nlohmann::json::object(), 0);

    fixture.harness->submit("!printf hi");
    for (int attempt = 0;
         attempt < 300 &&
         fixture.harness->submitted_count(std::string(protocol::method::kAgentPrompt)) == 0;
         ++attempt) {
        fixture.harness->drain_actions();
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    drain_fully(*fixture.harness);
    ASSERT_EQ(fixture.harness->submitted_count(
                  std::string(protocol::method::kAgentPrompt)),
              1U);
    const std::optional<nlohmann::json> params =
        fixture.harness->last_submitted_params(std::string(protocol::method::kAgentPrompt));
    ASSERT_TRUE(params.has_value());
    const std::string message = params->at("message").get<std::string>();
    EXPECT_NE(message.find("hi"), std::string::npos);
    EXPECT_NE(message.find("Exit: 0"), std::string::npos);
}

} // namespace
