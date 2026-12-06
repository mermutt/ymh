// The History catalog command moved to Claude Code's `/resume` spelling. The
// old `/sessions` spelling stays a hidden alias so existing muscle memory and
// scripts keep working; completion prefers the canonical name.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ymh/ui/command_registry.hpp"

namespace {

using namespace ymh::ui;

TEST(CommandRegistry, ResumeIsCanonicalSessionsIsAlias) {
    const CommandRegistry registry = CommandRegistry::builtin();

    const Command* resume = registry.find("resume");
    ASSERT_NE(resume, nullptr);
    EXPECT_EQ(resume->name, "resume");

    const Command* sessions = registry.find("sessions");
    ASSERT_NE(sessions, nullptr);
    EXPECT_EQ(sessions, resume);

    bool canonical_completion = false;
    for (const CompletionCandidate& candidate : registry.complete_candidates("res")) {
        if (candidate.spelling == "resume") {
            canonical_completion = true;
        }
        EXPECT_NE(candidate.spelling, "sessions");
    }
    EXPECT_TRUE(canonical_completion);
}

TEST(CommandRegistry, ClearStartsFreshContextAndClearViewKeepsIt) {
    const CommandRegistry registry = CommandRegistry::builtin();
    UiModel          model;
    SessionUiState   state;
    state.conversation.entries.emplace_back();
    CommandContext context(model);
    context.session          = &state;
    int created              = 0;
    context.create_session   = [&created] { ++created; };

    EXPECT_TRUE(registry.dispatch("/clear", context));
    EXPECT_EQ(created, 1);
    EXPECT_EQ(state.conversation.entries.size(), 1U);

    EXPECT_TRUE(registry.dispatch("/clear-view", context));
    EXPECT_TRUE(state.conversation.entries.empty());
}

TEST(CommandRegistry, ResumeAndSessionsOpenHistory) {
    const CommandRegistry registry = CommandRegistry::builtin();
    UiModel          model;
    CommandContext   context(model);
    int              calls = 0;
    context.sessions       = [&calls] { ++calls; };

    EXPECT_TRUE(registry.dispatch("/resume", context));
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(registry.dispatch("/sessions", context));
    EXPECT_EQ(calls, 2);
}

} // namespace
