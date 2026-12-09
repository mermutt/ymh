// User-global project identity: UUID + canonical root + pointer cache.

#include <gtest/gtest.h>

#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "test_support.hpp"
#include "ymh/session/project_store.hpp"

namespace {

using namespace ymh;
namespace fs = std::filesystem;

class ProjectStoreTest : public ::testing::Test {
protected:
    ProjectStoreTest() : previous_home_(std::getenv("HOME") == nullptr
                                            ? std::string{}
                                            : std::getenv("HOME")) {
        const std::string home = workspace_.root / "home";
        fs::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
    }

    ~ProjectStoreTest() override {
        if (previous_home_.empty()) {
            ::unsetenv("HOME");
        } else {
            ::setenv("HOME", previous_home_.c_str(), 1);
        }
    }

    class ScopedHostKey {
    public:
        explicit ScopedHostKey(std::string value) {
            if (const char* previous = std::getenv("YMH_HOST_KEY"); previous != nullptr) {
                previous_ = previous;
            }
            ::setenv("YMH_HOST_KEY", value.c_str(), 1);
        }
        ~ScopedHostKey() {
            if (previous_.has_value()) {
                ::setenv("YMH_HOST_KEY", previous_->c_str(), 1);
            } else {
                ::unsetenv("YMH_HOST_KEY");
            }
        }
        ScopedHostKey(const ScopedHostKey&)            = delete;
        ScopedHostKey& operator=(const ScopedHostKey&) = delete;

    private:
        std::optional<std::string> previous_;
    };

    ymh_test::TempWorkspace workspace_;
    std::string            previous_home_;
};

TEST_F(ProjectStoreTest, ResolveCreatesUuidMetadataAndPointer) {
    const fs::path root = workspace_.root / "project";
    fs::create_directories(root);

    const ProjectRecord project = resolve_project(root, "example");
    EXPECT_FALSE(project.id.value.empty());
    EXPECT_EQ(project.root, fs::canonical(root));
    EXPECT_EQ(project.title, "example");
    EXPECT_TRUE(fs::is_regular_file(project_metadata_path(project.id)));
    EXPECT_TRUE(fs::is_regular_file(project_pointer_path(root)));

    const std::optional<ProjectRecord> loaded = load_project(project.id);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->root, fs::canonical(root));

    const std::optional<ProjectRecord> by_root = find_project_by_root(root);
    ASSERT_TRUE(by_root.has_value());
    EXPECT_EQ(by_root->id, project.id);

    const ProjectRecord again = resolve_project(root, "ignored");
    EXPECT_EQ(again.id, project.id);
}

TEST_F(ProjectStoreTest, RootMatchRecoversAfterPointerDeletion) {
    const fs::path root = workspace_.root / "project";
    fs::create_directories(root);
    const ProjectRecord project = resolve_project(root, "example");

    fs::remove(project_pointer_path(root));
    const ProjectRecord again = resolve_project(root, "example");
    EXPECT_EQ(again.id, project.id);
    EXPECT_TRUE(fs::is_regular_file(project_pointer_path(root)));
}

TEST_F(ProjectStoreTest, MovedRootUsesThePointerAndUpdatesMetadata) {
    const fs::path old_root = workspace_.root / "old";
    fs::create_directories(old_root);
    const ProjectRecord project = resolve_project(old_root, "moved");

    const fs::path new_root = workspace_.root / "new";
    fs::rename(old_root, new_root);

    const ProjectRecord moved = resolve_project(new_root, "moved");
    EXPECT_EQ(moved.id, project.id);
    EXPECT_EQ(moved.root, fs::canonical(new_root));
    const std::optional<ProjectRecord> loaded = load_project(project.id);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->root, fs::canonical(new_root));
}

TEST_F(ProjectStoreTest, HostsGetDistinctProjectsForOneSharedRoot) {
    const fs::path root = workspace_.root / "project";
    fs::create_directories(root);

    ProjectRecord host_a_project;
    {
        ScopedHostKey host_a("host-a");
        host_a_project = resolve_project(root, "shared");
        EXPECT_EQ(host_a_project.host, "host-a");
        EXPECT_TRUE(fs::is_regular_file(project_pointer_path(root)));
        EXPECT_NE(project_pointer_path(root).filename().string().find("host-a"),
                  std::string::npos);
        ASSERT_TRUE(find_project_by_root(root).has_value());
        EXPECT_EQ(find_project_by_root(root)->id.value, host_a_project.id.value);
    }

    ProjectRecord host_b_project;
    {
        ScopedHostKey host_b("host-b");
        host_b_project = resolve_project(root, "shared");
        EXPECT_EQ(host_b_project.host, "host-b");
        EXPECT_NE(host_b_project.id.value, host_a_project.id.value);
        EXPECT_TRUE(fs::is_regular_file(project_pointer_path(root)));
        EXPECT_NE(project_pointer_path(root).filename().string().find("host-b"),
                  std::string::npos);

        // Each host sees only its own project for the shared root.
        const std::optional<ProjectRecord> found = find_project_by_root(root);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->id.value, host_b_project.id.value);
        const std::vector<ProjectRecord> projects = list_projects();
        ASSERT_EQ(projects.size(), 1U);
        EXPECT_EQ(projects.front().id.value, host_b_project.id.value);
    }

    {
        ScopedHostKey host_a("host-a");
        const std::optional<ProjectRecord> found = find_project_by_root(root);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->id.value, host_a_project.id.value);
        const std::vector<ProjectRecord> projects = list_projects();
        ASSERT_EQ(projects.size(), 1U);
        EXPECT_EQ(projects.front().id.value, host_a_project.id.value);
    }
}

TEST_F(ProjectStoreTest, AllowsHomeAndRefusesTheGlobalStore) {
    const fs::path home = std::getenv("HOME");
    const ProjectRecord project = resolve_project(home, "home");
    EXPECT_EQ(project.root, fs::canonical(home));
    EXPECT_TRUE(fs::is_regular_file(project_pointer_path(home)));
    EXPECT_TRUE(fs::is_regular_file(project_metadata_path(project.id)));

    // `$HOME/.ymh` is the global store nested inside the home project; the
    // store itself and its children are still not project roots.
    const fs::path global = global_project_root();
    fs::create_directories(global / "nested");
    EXPECT_THROW(static_cast<void>(resolve_project(global, "global")), std::runtime_error);
    EXPECT_THROW(static_cast<void>(resolve_project(global / "nested", "nested")),
                 std::runtime_error);
}

TEST_F(ProjectStoreTest, MigratesLegacySessionsIntoTheGlobalStore) {
    const fs::path root = workspace_.root / "project";
    fs::create_directories(root / ".ymh" / "sessions" / "legacy-session");
    {
        std::ofstream events{root / ".ymh" / "sessions" / "legacy-session" / "events.jsonl"};
        events << "{\"legacy\":true}\n";
    }
    const ProjectRecord project = resolve_project(root, "legacy");
    ASSERT_TRUE(migrate_legacy_project_store(project));
    EXPECT_TRUE(fs::is_regular_file(project_sessions_root(project.id) / "legacy-session" /
                                    "events.jsonl"));
    EXPECT_FALSE(fs::exists(root / ".ymh" / "sessions"));
    EXPECT_TRUE(migrate_legacy_project_store(project));
}

TEST_F(ProjectStoreTest, RuntimeKeyIsStableAndPathIndependent) {
    const fs::path root = workspace_.root / "project";
    fs::create_directories(root);
    const std::string first = runtime_key_for_root(root);
    const std::string second = runtime_key_for_root(root / ".");
    EXPECT_EQ(first, second);
    EXPECT_EQ(first.size(), 16U);
}

TEST_F(ProjectStoreTest, ImportsLegacyRegistryRootsOnce) {
    const fs::path root = workspace_.root / "legacy-project";
    fs::create_directories(root);
    const fs::path state = fs::path{std::getenv("HOME")} / ".local" / "state" / "ymh";
    fs::create_directories(state);

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open((state / "registry.db").c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
                          "CREATE TABLE workspaces(canonical_path TEXT, display_title TEXT);",
                          nullptr, nullptr, nullptr),
              SQLITE_OK);
    const std::string insert = "INSERT INTO workspaces VALUES('" + root.string() +
                               "', 'legacy-title');";
    ASSERT_EQ(sqlite3_exec(db, insert.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close_v2(db);

    const std::vector<ProjectRecord> projects = list_projects();
    ASSERT_EQ(projects.size(), 1U);
    EXPECT_EQ(projects.front().root, fs::canonical(root));
    EXPECT_EQ(projects.front().title, "legacy-title");
    ASSERT_EQ(list_projects().size(), 1U);
}

TEST_F(ProjectStoreTest, ListsProjectsInRootOrder) {
    const fs::path zeta = workspace_.root / "zeta";
    const fs::path alpha = workspace_.root / "alpha";
    fs::create_directories(zeta);
    fs::create_directories(alpha);
    (void)resolve_project(zeta, "zeta");
    (void)resolve_project(alpha, "alpha");
    const std::vector<ProjectRecord> projects = list_projects();
    ASSERT_EQ(projects.size(), 2U);
    EXPECT_EQ(projects[0].root.filename(), "alpha");
    EXPECT_EQ(projects[1].root.filename(), "zeta");
}

} // namespace
