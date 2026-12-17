// Scrolling and clipboard interaction coverage for the supervisor TUI.

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <ftxui/component/event.hpp>

#include "test_support.hpp"

#include "ymh/registry/registry.hpp"
#include "ymh/transport/protocol.hpp"
#include "ymh/ui/supervisor_harness.hpp"
#include "ymh/ui/terminal_layer.hpp"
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
                ("ymh-scroll-" + std::to_string(stamp) + "-" + std::to_string(++counter));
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
    return AttachIdentity{protocol::ClientInstanceId{"scroll-ui"},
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

struct ScrollFixture {
    ScrollFixture()
        : previous_home(std::getenv("HOME") == nullptr ? std::string{} : std::getenv("HOME")),
          root(), registry(WorkspaceRegistry::open(registry_config(root.path()))) {
        const std::filesystem::path home = root.path() / "home";
        std::filesystem::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
        std::filesystem::create_directories(root.path() / "ws");
        const WorkspaceRecord row = registry->registerWorkspace(root.path() / "ws", "scroll");
        session = SessionId{"scroll-session"};

        SupervisorRunOptions options;
        options.registry = registry.get();
        options.identity = test_identity();
        harness          = make_supervisor_harness(std::move(options));

        WorkspaceModel model;
        model.id           = row.id;
        model.title        = "scroll";
        model.cwd          = (root.path() / "ws").string();
        model.daemonStatus = DaemonStatus::Attached;
        model.live         = true;
        SessionCell cell;
        cell.id = session;
        model.sessions.push_back(cell);
        harness->seed_active_workspace(model);
        harness->activate_session(row.id, session);
        drain_fully();
    }

    ~ScrollFixture() {
        harness.reset();
        registry.reset();
        if (previous_home.empty()) {
            ::unsetenv("HOME");
        } else {
            ::setenv("HOME", previous_home.c_str(), 1);
        }
    }

    void drain_fully(int times = 4) {
        for (int index = 0; index < times; ++index) {
            harness->drain_actions();
        }
    }

    SessionUiState& state() {
        SessionUiState* value = harness->mutable_model().session(session);
        EXPECT_NE(value, nullptr);
        return *value;
    }

    void seed_scroll(int top, int content, int viewport, bool following) {
        SessionUiState& view = state();
        view.scroll.top           = top;
        view.scroll.content_rows  = content;
        view.scroll.viewport_rows = viewport;
        view.scroll.following     = following;
    }

    static ftxui::Event wheel(ftxui::Mouse::Button button) {
        ftxui::Mouse mouse;
        mouse.button = button;
        mouse.motion = ftxui::Mouse::Pressed;
        return ftxui::Event::Mouse("", mouse);
    }

    std::string                        previous_home;
    TempDir                            root;
    std::unique_ptr<WorkspaceRegistry> registry;
    SessionId                          session;
    std::unique_ptr<SupervisorHarness> harness;
};

TEST(UiScroll, CtrlArrowScrollsSingleLine) {
    ScrollFixture fixture;
    fixture.seed_scroll(50, 100, 10, false);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::ArrowUpCtrl));
    EXPECT_EQ(fixture.state().scroll.top, 49);
    EXPECT_FALSE(fixture.state().scroll.following);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::ArrowDownCtrl));
    EXPECT_EQ(fixture.state().scroll.top, 50);

    ASSERT_TRUE(fixture.harness->dispatch_key("ctrl-up"));
    EXPECT_EQ(fixture.state().scroll.top, 49);
    ASSERT_TRUE(fixture.harness->dispatch_key("ctrl-down"));
    EXPECT_EQ(fixture.state().scroll.top, 50);
}

TEST(UiScroll, CtrlArrowStartsFromBottomWhenFollowing) {
    ScrollFixture fixture;
    fixture.seed_scroll(90, 100, 10, true);

    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::ArrowUpCtrl));
    EXPECT_EQ(fixture.state().scroll.top, 89);
    EXPECT_FALSE(fixture.state().scroll.following);
}

TEST(UiScroll, MouseWheelScrollsConversation) {
    ScrollFixture fixture;
    fixture.seed_scroll(50, 100, 10, false);

    ASSERT_TRUE(fixture.harness->dispatch_event(
        ScrollFixture::wheel(ftxui::Mouse::WheelDown)));
    EXPECT_EQ(fixture.state().scroll.top, 53);

    ASSERT_TRUE(fixture.harness->dispatch_event(
        ScrollFixture::wheel(ftxui::Mouse::WheelUp)));
    EXPECT_EQ(fixture.state().scroll.top, 50);

    ASSERT_TRUE(fixture.harness->dispatch_key("wheel-down"));
    EXPECT_EQ(fixture.state().scroll.top, 53);
}

TEST(UiScroll, MouseWheelUpStartsFromBottomWhenFollowing) {
    ScrollFixture fixture;
    fixture.seed_scroll(90, 100, 10, true);

    ASSERT_TRUE(fixture.harness->dispatch_event(
        ScrollFixture::wheel(ftxui::Mouse::WheelUp)));
    EXPECT_EQ(fixture.state().scroll.top, 87);
    EXPECT_FALSE(fixture.state().scroll.following);

    ASSERT_TRUE(fixture.harness->dispatch_event(
        ScrollFixture::wheel(ftxui::Mouse::WheelDown)));
    EXPECT_EQ(fixture.state().scroll.top, 90);
    EXPECT_TRUE(fixture.state().scroll.following);
}

TEST(Clipboard, Base64AndOsc52Sequence) {
    EXPECT_EQ(base64_encode(""), "");
    EXPECT_EQ(base64_encode("f"), "Zg==");
    EXPECT_EQ(base64_encode("fo"), "Zm8=");
    EXPECT_EQ(base64_encode("foo"), "Zm9v");
    EXPECT_EQ(base64_encode(std::string_view("\x00\xff", 2)), "AP8=");
    EXPECT_EQ(osc52_sequence("hi"), "\x1b]52;c;aGk=\x1b\\");
}

TEST(Clipboard, CopyCommandWritesOsc52ToTerminal) {
    ScrollFixture fixture;
    SessionUiState& view = fixture.state();
    ConversationEntry user;
    user.role = ConversationRole::User;
    user.text = "hello";
    ConversationEntry assistant;
    assistant.role = ConversationRole::Assistant;
    assistant.text = "world";
    view.conversation.entries.push_back(user);
    view.conversation.entries.push_back(assistant);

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
    const int flags = ::fcntl(master, F_GETFL, 0);
    ASSERT_GE(flags, 0);
    ASSERT_EQ(::fcntl(master, F_SETFL, flags | O_NONBLOCK), 0);

    fixture.harness->install_bracketed_paste_terminal(slave);
    ASSERT_TRUE(fixture.harness->dispatch_command_line("/copy"));

    const std::string expected = osc52_sequence("world");
    std::string       received;
    const auto        deadline = std::chrono::steady_clock::now() + 500ms;
    while (received.find(expected) == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
        char          buffer[4096];
        const ssize_t count = ::read(master, buffer, sizeof(buffer));
        if (count > 0) {
            received.append(buffer, static_cast<std::size_t>(count));
        } else {
            std::this_thread::sleep_for(5ms);
        }
    }
    EXPECT_NE(received.find(expected), std::string::npos) << received;

    ::close(slave);
    ::close(master);
}

TEST(Clipboard, PasteKeyFallsBackToTerminalPasteNoticeWhenNoClipboardTool) {
    ScrollFixture fixture;
    ::unsetenv("DISPLAY");
    ::unsetenv("WAYLAND_DISPLAY");
    ASSERT_TRUE(fixture.harness->dispatch_event(ftxui::Event::CtrlV));
    EXPECT_FALSE(fixture.harness->model().notices.empty());
    EXPECT_NE(fixture.harness->model().notices.back().text.find("paste"),
              std::string::npos);
}

} // namespace
