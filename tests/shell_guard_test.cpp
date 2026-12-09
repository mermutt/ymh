#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "test_support.hpp"

#include "ymh/policy/critical_path.hpp"
#include "ymh/policy/permission_policy.hpp"
#include "ymh/policy/shell_guard.hpp"

namespace {

using ymh::PermissionConfig;
using ymh::PermissionRequest;
using ymh::PolicyRule;
using ymh::PolicyVerdict;
using ymh::RulePermissionPolicy;
using ymh::ShellClassification;
using ymh_test::TempWorkspace;

ShellClassification classify(const std::filesystem::path& root, std::string command) {
    PermissionRequest request;
    request.tool      = "shell";
    request.arguments = nlohmann::json{{"command", std::move(command)}};
    request.root      = root;
    request.roots     = {root};
    return ymh::classify_shell_request(request);
}

TEST(ShellGuard, DotYmhInRegexIsNotAPath) {
    TempWorkspace workspace;
    const ShellClassification classification = classify(
        workspace.root, "cd " + workspace.root.string() +
                            " && grep -n \"foo|.ymh\" docs/file.md | head -20");
    EXPECT_FALSE(classification.path_protected);
}

TEST(ShellGuard, ExactSecondCommandWithDotLlmPathIsNotProtected) {
    TempWorkspace workspace;
    const ShellClassification classification = classify(
        workspace.root,
        "cd " + workspace.root.string() +
            " && grep -nE '^###.*(6\\.4|p\\.)[0-9]*' "
            "'.llm/wiki/pages/project/dld/euclid/nvme_completion_status/nvme_completion_status.md'"
            " | head -25");
    EXPECT_FALSE(classification.path_protected);
}

TEST(ShellGuard, ExactSecondCommandWithDotYmhPathIsReadable) {
    TempWorkspace workspace;
    const ShellClassification classification = classify(
        workspace.root,
        "cd " + workspace.root.string() +
            " && grep -nE '^###.*(6\\.4|p\\.)[0-9]*' "
            "'.ymh/wiki/pages/project/dld/euclid/nvme_completion_status/nvme_completion_status.md'"
            " | head -25");
    EXPECT_FALSE(classification.path_protected);
}

ymh::PolicyVerdict evaluate_shell(const std::filesystem::path& root,
                                  std::string command, bool allow_shell = true) {
    PermissionConfig config;
    if (allow_shell) {
        PolicyRule rule;
        rule.tool   = "shell";
        rule.effect = PolicyVerdict::Allow;
        rule.id     = "shell.allow";
        config.rules.push_back(std::move(rule));
    }
    RulePermissionPolicy policy(std::move(config));
    PermissionRequest    request;
    request.tool      = "shell";
    request.arguments = nlohmann::json{{"command", std::move(command)}};
    request.root      = root;
    request.roots     = {root};
    return policy.evaluate(request);
}

TEST(ShellGuard, SafeYmhReadIsAllowedByShellRule) {
    TempWorkspace workspace;
    const PolicyVerdict verdict = evaluate_shell(
        workspace.root,
        "cd " + workspace.root.string() +
            " && grep -n \"foo|.ymh\" '.ymh/wiki/pages/file.md' | head -20");
    EXPECT_EQ(verdict, PolicyVerdict::Allow);
}

TEST(ShellGuard, SafeYmhReadWithoutAShellRuleAsks) {
    TempWorkspace workspace;
    EXPECT_EQ(evaluate_shell(workspace.root, "cat .ymh/wiki/file.md", /*allow_shell=*/false),
              PolicyVerdict::Ask);
}

TEST(ShellGuard, NestedYmhUserContentIsReadable) {
    TempWorkspace workspace;
    EXPECT_EQ(evaluate_shell(workspace.root, "grep -n foo .ymh/wiki/a/b.md"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "cat .ymh/skills/x/SKILL.md"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "find .ymh/wiki -type f"),
              PolicyVerdict::Allow);
}

TEST(ShellGuard, UnknownYmhSubdirectoryStaysDenied) {
    TempWorkspace workspace;
    EXPECT_EQ(evaluate_shell(workspace.root, "cat .ymh/notes/file.md"),
              PolicyVerdict::Deny);
}

TEST(ShellGuard, SensitiveYmhReadsStayDenied) {
    TempWorkspace workspace;
    const std::string root = workspace.root.string();
    for (const std::string& target :
         {".ymh/sessions/abc/events.jsonl", ".ymh/daemon.lock", ".ymh/config.jsonc",
          ".ymh/permissions.jsonc", ".ymh/host.log", ".ymh/checkpoints/x",
          ".ymh/transcripts/t.jsonl", ".ymh/handoffs/h.md", ".ymh/mcp/m.stderr.log"}) {
        EXPECT_EQ(evaluate_shell(workspace.root, "cat " + target), PolicyVerdict::Deny)
            << target;
    }
    EXPECT_EQ(evaluate_shell(workspace.root, "grep -r foo .ymh"), PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "grep -r foo .ymh/wiki/*"), PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "cd " + root + " && cat .ymh/sessions/x"),
              PolicyVerdict::Deny);
}

TEST(ShellGuard, YmhWritesStayDenied) {
    TempWorkspace workspace;
    EXPECT_EQ(evaluate_shell(workspace.root, "echo hi > .ymh/wiki/file.md"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "cp foo .ymh/wiki/file.md"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "rm .ymh/wiki/file.md"), PolicyVerdict::Deny);
}

TEST(ShellGuard, DotYmhMetadataPathIsProtected) {
    TempWorkspace workspace;
    const ShellClassification classification = classify(
        workspace.root,
        "grep -n foo " + workspace.root.string() + "/.ymh/sessions/abc/events.jsonl");
    EXPECT_TRUE(classification.path_protected);
}

// A heredoc body is stdin data, never shell syntax. A quoted delimiter also
// disables expansion, so redirects/backticks inside the body must not make the
// command critical.
ymh::CriticalPathResult critical_for(const std::filesystem::path& root,
                                     const std::string&           command) {
    PermissionRequest request;
    request.tool      = "shell";
    request.arguments = nlohmann::json{{"command", command}};
    request.root      = root;
    request.roots     = {root};
    return ymh::critical_path(request);
}

TEST(ShellGuard, QuotedHeredocRedirectIsNotACriticalPath) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && cat <<'EOF'\n"
        "echo hi > /etc/passwd\n"
        "EOF\n";
    const ShellClassification classification = classify(workspace.root, command);
    EXPECT_EQ(classification.risk, ymh::ShellCommandRisk::None);
    EXPECT_FALSE(classification.path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, QuotedHeredocBackticksAreLiteral) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && python3 - <<'PY'\n"
        "s = open('plan.md').read()\n"
        "# a > /etc/passwd and `rm -rf /etc` are data here\n"
        "PY\n";
    EXPECT_EQ(classify(workspace.root, command).risk, ymh::ShellCommandRisk::None);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, UnquotedHeredocSubstitutionIsStillCritical) {
    TempWorkspace workspace;
    // No quotes on the delimiter: the shell runs `$(...)` in the body.
    const std::string command =
        "cd " + workspace.root.string() +
        " && cat <<EOF\n"
        "$(rm -rf /etc)\n"
        "EOF\n";
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Ask);
    EXPECT_TRUE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, UnquotedHeredocRedirectIsData) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && cat <<EOF\n"
        "echo hi > /etc/passwd\n"
        "EOF\n";
    // The redirect is body text, not a shell operator; only the substitution
    // scan matters for an unquoted body.
    EXPECT_EQ(classify(workspace.root, command).risk, ymh::ShellCommandRisk::None);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, DashHeredocSkipsTabIndentedBody) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && cat <<-'EOF'\n"
        "\techo hi > /etc/passwd\n"
        "\tEOF\n";
    EXPECT_EQ(classify(workspace.root, command).risk, ymh::ShellCommandRisk::None);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, HereStringOperandIsNotAHeredoc) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() + " && cat <<< 'echo hi > /etc/passwd'";
    EXPECT_EQ(classify(workspace.root, command).risk, ymh::ShellCommandRisk::None);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

// A sed program is not a path operand. `s/=.*//` splits at `=` into a
// root-level `.*` glob that matches `.git`; scanning it as a path made every
// redaction command a protected-path deny.
TEST(ShellGuard, SedSubstitutionRegexIsProgramText) {
    TempWorkspace workspace;
    const ShellClassification classification = classify(workspace.root, "sed 's/=.*//p'");
    EXPECT_FALSE(classification.path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, "sed 's/=.*//p'"), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, "sed 's/=.*//p'").critical);
}

TEST(ShellGuard, SedReadsOutsideFileWithoutAPathDeny) {
    TempWorkspace workspace;
    const std::string command =
        "sed -n 's/=.*/=<redacted>/' ~/.claude/.env; echo '----env----'; "
        "env | cut -d= -f1 | grep -i -E 'github|gh|token'";
    EXPECT_FALSE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, RedactionPipelineIsNotAProtectedPath) {
    TempWorkspace workspace;
    const std::string command =
        "grep -o '^[A-Za-z]*' ~/.claude/.env 2>/dev/null | head -20; echo '----'; "
        "env | grep -i -E 'github|gh_' | sed 's/=.*/=<redacted>/'";
    EXPECT_FALSE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, SedWriteCommandPathStaysProtected) {
    TempWorkspace workspace;
    EXPECT_TRUE(classify(workspace.root, "sed 's/a/b/w .git/config'").path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, "sed 's/a/b/w .git/config'"),
              PolicyVerdict::Deny);
}

TEST(ShellGuard, SedReadCommandPathStaysProtected) {
    TempWorkspace workspace;
    EXPECT_TRUE(classify(workspace.root, "sed 'r .git/config'").path_protected);
}

// grep/rg exclusion and inclusion operands are globs, not paths. Treating
// `--exclude-dir=.git` as a `.git` read denied a read-only search.
TEST(ShellGuard, GrepExcludeDirIsNotAPath) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && grep -rIl -i 'usage|AI-generated' --exclude-dir=build --exclude-dir=.git .";
    EXPECT_FALSE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, GrepExcludeDirOperandIsNotAPath) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() + " && grep -rIl --exclude-dir .git .";
    EXPECT_FALSE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
}

TEST(ShellGuard, GrepExcludeFromFileStaysAPath) {
    TempWorkspace workspace;
    EXPECT_TRUE(classify(workspace.root,
                         "grep -rIl --exclude-from=.git/config pattern .").path_protected);
}

TEST(ShellGuard, RepositorySearchWithDotGitExcludeIsAllowed) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && ls .github 2>/dev/null; ls .github/* 2>/dev/null | head -30; "
        "grep -rIl -i \"usage checklist\\|AI-generated\\|generated by AI\" "
        "--exclude-dir=build --exclude-dir=.git . 2>/dev/null | head";
    EXPECT_FALSE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

// The substitution's inner command is classified separately. A read-only
// outer command must not re-scan the inner `.git/...` text as a path operand;
// the plain `cat .git/rebase-merge/...` form has been allowed since 113-D2.
TEST(ShellGuard, QuotedGitMetadataSubstitutionIsAllowed) {
    TempWorkspace workspace;
    const std::string command =
        "cd " + workspace.root.string() +
        " && echo \"=== head: $(cat .git/rebase-merge/head-name) ===\""
        " && echo \"=== onto: $(cat .git/rebase-merge/onto) ===\"";
    EXPECT_FALSE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
}

TEST(ShellGuard, LsMayGlobGitMetadataNamesButCatMayNot) {
    TempWorkspace workspace;
    std::filesystem::create_directories(workspace.root / ".git");
    EXPECT_EQ(evaluate_shell(workspace.root, "ls .git/*.lock"), PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "ls .git/*"), PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "cat .git/*.lock"), PolicyVerdict::Deny);
}

TEST(ShellGuard, GitStatusDiagnosticWithLockNameGlobIsAllowed) {
    TempWorkspace workspace;
    std::filesystem::create_directories(workspace.root / ".git");
    const std::string command =
        "cd " + workspace.root.string() +
        " && git log --oneline -3; echo ===; cat .git/MERGE_HEAD 2>/dev/null; "
        "ls .git/*.lock 2>/dev/null; git status | head -20";
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Allow);
    EXPECT_FALSE(critical_for(workspace.root, command).critical);
}

TEST(ShellGuard, QuotedGitConfigSubstitutionStaysDenied) {
    TempWorkspace workspace;
    const std::string command = "echo \"$(cat .git/config)\"";
    EXPECT_TRUE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Deny);
}

TEST(ShellGuard, QuotedGitHookSubstitutionStaysDenied) {
    TempWorkspace workspace;
    const std::string command = "echo \"$(cat .git/hooks/pre-commit)\"";
    EXPECT_TRUE(classify(workspace.root, command).path_protected);
    EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Deny);
}

// A read-only outer command must not launder a mutating git command hidden in
// a substitution: the nested scope still carries hard-protected subcommands
// (`config` write, `clean`) and approvable metadata writes (`branch -D`).
TEST(ShellGuard, QuotedMutatingGitSubstitutionStaysDenied) {
    TempWorkspace workspace;
    for (const std::string& command :
         {std::string{"echo \"$(git config user.name Test)\""},
          std::string{"echo \"$(git clean -fdx)\""},
          std::string{"echo \"$(git branch -D main)\""}}) {
        EXPECT_EQ(evaluate_shell(workspace.root, command), PolicyVerdict::Deny) << command;
    }
}

// A `cd` changes where later relative operands resolve. The guard used to scan
// every segment against the starting workspace root, so a scratch `.ymh` under
// /tmp was mistaken for the workspace's own protected metadata.
TEST(ShellGuard, CdMovesTheProtectedYmhBoundary) {
    TempWorkspace workspace;
    const std::string root = workspace.root.string();
    EXPECT_EQ(evaluate_shell(workspace.root, "mkdir -p /tmp/skillprobe/.ymh"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "cd /tmp/skillprobe && mkdir -p .ymh"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "cd /tmp/skillprobe && cat > /tmp/skillprobe/.ymh/trust.json"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "cd /tmp/skillprobe && cat > .ymh/trust.json"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "cd " + root + "/sub && mkdir -p .ymh"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "cd " + root + "/sub && cat > .ymh/x"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "mkdir -p .ymh"), PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "cd " + root + " && mkdir -p .ymh"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "cd " + root + " && cat > .ymh/x"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "cd /tmp/skillprobe && cat > " + root + "/.ymh/trust.json"),
              PolicyVerdict::Deny);
    // A cd in a pipeline or after `||` may not move the current shell's cwd;
    // keep resolving against the workspace root there.
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "cd /tmp/skillprobe | cat > " + root + "/.ymh/x"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "cd /tmp/skillprobe || cat > " + root + "/.ymh/x"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "cd /tmp/skillprobe; cat > " + root + "/.ymh/x"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root,
                             "true || cd /tmp/skillprobe && cat > " + root + "/.ymh/x"),
              PolicyVerdict::Deny);
}

// `git config <key>` and `git config --local <key>` read; a second positional
// or a mutation flag writes and stays hard-protected.
TEST(ShellGuard, GitConfigReadFormIsAllowed) {
    TempWorkspace workspace;
    EXPECT_EQ(evaluate_shell(workspace.root, "git config rebase.conflictStyle"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config --local rebase.conflictStyle"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config --show-origin rebase.conflictStyle"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config --get rebase.conflictStyle"),
              PolicyVerdict::Allow);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config -l"), PolicyVerdict::Allow);
}

TEST(ShellGuard, GitConfigWriteFormStaysDenied) {
    TempWorkspace workspace;
    EXPECT_EQ(evaluate_shell(workspace.root, "git config user.name Test"), PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config --unset user.name"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config --add user.name Test"),
              PolicyVerdict::Deny);
    EXPECT_EQ(evaluate_shell(workspace.root, "git config --edit"), PolicyVerdict::Deny);
}

} // namespace
