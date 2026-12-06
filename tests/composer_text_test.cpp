// Claude Code input affordances: `@path` mention parsing and `!command` shell
// detection. Pure helpers shared by the supervisor's key handlers.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ymh/ui/composer_text.hpp"
#include "ymh/ui/permission_mode.hpp"

namespace {

using namespace ymh::ui;

TEST(ComposerText, MentionQueryTracksTheActiveToken) {
    const std::string draft = "explain @src/fo";
    const auto        query = mention_query(draft, draft.size());
    ASSERT_TRUE(query.has_value());
    EXPECT_EQ(query->at, 8U);
    EXPECT_EQ(query->end, draft.size());
    EXPECT_EQ(query->text, "src/fo");

    const std::string email = "mail foo@bar.com";
    EXPECT_FALSE(mention_query(email, email.size()).has_value());
    EXPECT_FALSE(mention_query("@src/foo and", 12).has_value());
    const std::string spaced = "@src/foo bar";
    EXPECT_FALSE(mention_query(spaced, spaced.size()).has_value());
}

TEST(ComposerText, ExtractMentionsHandlesQuotesAndDeduplicates) {
    const std::vector<std::string> paths =
        extract_mentions("see @src/a.cpp, @\"docs/my file.md\" and @src/a.cpp");
    ASSERT_EQ(paths.size(), 2U);
    EXPECT_EQ(paths[0], "src/a.cpp");
    EXPECT_EQ(paths[1], "docs/my file.md");

    EXPECT_TRUE(extract_mentions("me@example.com").empty());
}

TEST(ComposerText, FormatMentionQuotesPathsWithSpaces) {
    EXPECT_EQ(format_mention("src/a.cpp"), "@src/a.cpp");
    EXPECT_EQ(format_mention("docs/my file.md"), "@\"docs/my file.md\"");
}

TEST(ComposerText, MentionContextIsAPathReference) {
    const std::string text = append_mention_context("look", {"src/a.cpp", "docs/b.md"});
    EXPECT_NE(text.find("Referenced paths"), std::string::npos);
    EXPECT_NE(text.find("- src/a.cpp"), std::string::npos);
    EXPECT_NE(text.find("- docs/b.md"), std::string::npos);
}

TEST(ComposerText, ShellCommandRequiresALeadingBang) {
    EXPECT_EQ(shell_command("!ls -la").value_or(""), "ls -la");
    EXPECT_EQ(shell_command("!  git status").value_or(""), "git status");
    EXPECT_FALSE(shell_command("!").has_value());
    EXPECT_FALSE(shell_command("ls").has_value());
    EXPECT_FALSE(shell_command(" !ls").has_value());
}

TEST(PermissionMode, CyclesBuildPlanReadOnly) {
    PermissionMode mode = permission_mode_from(false, "workspace-write");
    EXPECT_EQ(mode, PermissionMode::Build);
    mode = next_permission_mode(mode);
    EXPECT_EQ(mode, PermissionMode::Plan);
    mode = next_permission_mode(mode);
    EXPECT_EQ(mode, PermissionMode::ReadOnly);
    mode = next_permission_mode(mode);
    EXPECT_EQ(mode, PermissionMode::Build);
    EXPECT_EQ(permission_mode_from(true, "read-only"), PermissionMode::Plan);
    EXPECT_EQ(permission_mode_from(false, "read-only"), PermissionMode::ReadOnly);
    EXPECT_EQ(permission_mode_from(false, "danger-full-access"),
              PermissionMode::DangerFullAccess);
    EXPECT_EQ(next_permission_mode(PermissionMode::DangerFullAccess),
              PermissionMode::Build);

    // A read-only baseline never widens: only read-only <-> plan.
    EXPECT_EQ(next_permission_mode(PermissionMode::ReadOnly, false),
              PermissionMode::Plan);
    EXPECT_EQ(next_permission_mode(PermissionMode::Plan, false),
              PermissionMode::ReadOnly);
    EXPECT_EQ(next_permission_mode(PermissionMode::Build, false),
              PermissionMode::ReadOnly);
}

} // namespace
