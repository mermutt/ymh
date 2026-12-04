#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "test_support.hpp"

#include "ymh/config/config.hpp"
#include "ymh/core/logger.hpp"
#include "ymh/execution/environment.hpp"
#include "ymh/skills/frontmatter.hpp"
#include "ymh/skills/skill_catalog.hpp"
#include "ymh/skills/skill_roots.hpp"
#include "ymh/skills/skill_tool.hpp"
#include "ymh/skills/skill_types.hpp"

namespace {

using ymh::LocalEnvironment;
using ymh::NullLogger;
using ymh::SkillCatalog;
using ymh::SkillCatalogConfig;
using ymh::SkillTrust;
using ymh_test::TempWorkspace;

constexpr std::size_t kMaxFrontmatter = 4u * 1024u;
constexpr std::size_t kMaxDescription = 512;

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream{path, std::ios::binary};
    stream << content;
}

// The exact shape of the user's skill: a bare header (no `---`), an underscore
// id, `tools:` instead of `allowed-tools`, and a decorative `====` body.
const char* kOpenCodeStyleSkill = R"(name: improve_ut
description: Improve the code coverage of an existing Louvre/Nik project
tools: bash, read, write, edit
==============================================================
You are a **Coverage Improvement Specialist** for the Louvre/Nik project.
==============================================================
# Skill: Improve Unit Test Coverage

Iteratively raise the coverage of an existing golden-file test suite.
)";

// Claude Code command-style skills advertise their accepted arguments. The
// hint must load cleanly and be available to the skill tool.
const char* kClaudeCreateUtSkill = R"(---
name: create_ut
description: |
  Create a new golden-file unit test for a Nike module, build and run it until it passes,
  report its code coverage, then hand off to improve_ut to push toward 100% coverage.
  Use when asked to add a unit test for a module name or directory
  (e.g. "create a UT for tagm", "add a unit test for hil/tagm", "create_ut").
argument-hint: "<module name or source directory>"
allowed-tools: Read, Write, Edit, Bash, Grep, Glob
---

Create a golden-file unit test using the module argument.
)";

// The shape used at work: an unquoted `[pr-number] ...` hint, which is a plain
// string rather than a YAML flow sequence, and a body that branches on
// `$ARGUMENTS`.
const char* kNikeClinkoSkill = R"(---
name: nike-clinko
description: |
  clinko(AI 리뷰어) 작업의 단일 진입점.
  - 인자 없음: PR을 올리기 전 현재 브랜치 diff를 미리 리뷰한다.
argument-hint: [pr-number] (omit = pre-PR local diff review)
allowed-tools: Read, Bash, Grep, Glob
---

# clinko

- `$ARGUMENTS`가 숫자면 **Mode B**.
- 비어 있거나 숫자가 아니면 **Mode A**.
)";

TEST(SkillFrontmatter, AcceptsBareOpenCodeHeaderWithUnderscoreName) {
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(kOpenCodeStyleSkill, "improve_ut", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.name.value, "improve_ut");
    EXPECT_EQ(parsed.meta.description,
              "Improve the code coverage of an existing Louvre/Nik project");
    ASSERT_EQ(parsed.meta.allowed_tools.size(), 4U);
    EXPECT_EQ(parsed.meta.allowed_tools[0], "bash");
    EXPECT_EQ(parsed.meta.allowed_tools[3], "edit");
    EXPECT_NE(parsed.body.find("# Skill: Improve Unit Test Coverage"), std::string::npos);
    EXPECT_NE(parsed.body.find("You are a **Coverage Improvement Specialist**"),
              std::string::npos);
}

TEST(SkillFrontmatter, FencedOpenCodeNameIsADisplayLabelNotTheId) {
    const std::string content = R"(---
name: Git Release
description: Prepare a repository release
metadata:
  opencode/autoinvoke: false
---

## Workflow
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "git-release", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.name.value, "git-release");
    EXPECT_EQ(parsed.meta.display_name, "Git Release");
    EXPECT_NE(parsed.body.find("## Workflow"), std::string::npos);
    ASSERT_FALSE(parsed.warnings.empty());
}

TEST(SkillFrontmatter, AcceptsLiteralBlockDescription) {
    const std::string content = R"(---
name: nike-guide
description: |
  Nike 프로젝트에 준비된 skill / subagent 전체 목록과
  각 항목의 용도를 정리한다.
---
Body
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.description,
              "Nike 프로젝트에 준비된 skill / subagent 전체 목록과 각 항목의 용도를 정리한다.");
    EXPECT_NE(parsed.body.find("Body"), std::string::npos);
}

TEST(SkillFrontmatter, AcceptsFoldedBlockDescriptionAndChomping) {
    const std::string content = R"(---
name: nike-guide
description: >-
  First wrapped line
  second wrapped line.
---
Body
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.description, "First wrapped line second wrapped line.");
}

TEST(SkillFrontmatter, BlockScalarFenceLineIsContent) {
    const std::string content = R"(---
name: nike-guide
description: |
  first line
  ---
  third line
---
Body starts here
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.description, "first line --- third line");
    EXPECT_NE(parsed.body.find("Body starts here"), std::string::npos);
}

TEST(SkillFrontmatter, BareHeaderWithBlockScalarAndBlankLine) {
    const std::string content = R"(name: nike-guide
description: |
  first paragraph

  second paragraph
# Body starts here
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.description, "first paragraph second paragraph");
    EXPECT_NE(parsed.body.find("# Body starts here"), std::string::npos);
}

TEST(SkillFrontmatter, ClosingFenceAtEofIsAccepted) {
    const std::string content = "---\nname: nike-guide\ndescription: Short.\n---";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.description, "Short.");
    EXPECT_TRUE(parsed.body.empty());
}

TEST(SkillFrontmatter, WorkStyleWrappedDescriptionKeepsTriggerKeywords) {
    const std::string content = R"(---
name: nike-debug
description: |
  Nike 시뮬레이션 hang(데드락), assertion 실패, 패킷 흐름/순서 문제를 진단한다.
  .llm/wiki/pages/workflows/debugging.md 방법론에 따라 조사한다.
  Proactively invoke this skill (do NOT answer directly) when the user reports
  a simulation hang, deadlock, assertion failure, or packet flow/ordering.
  Trigger keywords: "디버깅", "debugging", "hang", "deadlock", "assert"
allowed-tools: Read, Write, Edit, Bash, Grep, Glob
---

Diagnose a simulation hang.
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-debug", 16u * 1024u, 2048);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_NE(parsed.meta.description.find("Trigger keywords:"), std::string::npos);
    EXPECT_NE(parsed.meta.description.find("\"deadlock\""), std::string::npos);
    ASSERT_EQ(parsed.meta.allowed_tools.size(), 6U);
    EXPECT_EQ(parsed.meta.allowed_tools[0], "Read");
    EXPECT_EQ(parsed.meta.allowed_tools[5], "Glob");
    EXPECT_NE(parsed.body.find("Diagnose a simulation hang."), std::string::npos);
}

TEST(SkillFrontmatter, AcceptsClaudeArgumentHintWithoutWarning) {
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(kClaudeCreateUtSkill, "create_ut", kMaxFrontmatter, 2048);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_TRUE(parsed.warnings.empty());
    EXPECT_EQ(parsed.meta.argument_hint, "<module name or source directory>");
    EXPECT_NE(parsed.meta.description.find("golden-file unit test"), std::string::npos);
    ASSERT_EQ(parsed.meta.allowed_tools.size(), 6U);
    EXPECT_EQ(parsed.meta.allowed_tools[0], "Read");
    EXPECT_EQ(parsed.meta.allowed_tools[5], "Glob");
    EXPECT_NE(parsed.body.find("module argument"), std::string::npos);
}

TEST(SkillFrontmatter, AcceptsUnquotedBracketArgumentHint) {
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(kNikeClinkoSkill, "nike-clinko", 16u * 1024u, 4096);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_TRUE(parsed.warnings.empty());
    EXPECT_EQ(parsed.meta.argument_hint,
              "[pr-number] (omit = pre-PR local diff review)");
    EXPECT_NE(parsed.body.find("$ARGUMENTS"), std::string::npos);
}

TEST(SkillArguments, SubstitutesEveryTokenWithoutRecursiveExpansion) {
    EXPECT_EQ(ymh::substitute_arguments("Mode `$ARGUMENTS`", "1234"), "Mode `1234`");
    EXPECT_EQ(ymh::substitute_arguments("Mode `$ARGUMENTS`", ""), "Mode ``");
    EXPECT_EQ(ymh::substitute_arguments("$ARGUMENTS and $ARGUMENTS", "$ARGUMENTS"),
              "$ARGUMENTS and $ARGUMENTS");
}

TEST(SkillFrontmatter, LongKoreanBlockFitsExtendedFrontmatterBudget) {
    std::string description;
    for (int index = 0; index < 1600; ++index) {
        description += "가";
    }
    const std::string content = "---\nname: nike-guide\ndescription: |\n  " +
                                description + "\n---\nBody\n";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", 16u * 1024u, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_LE(parsed.meta.description.size(), kMaxDescription);
    EXPECT_FALSE(parsed.warnings.empty());
}

TEST(SkillFrontmatter, DescriptionTruncationKeepsUtf8Boundaries) {
    const std::string content = R"(---
name: nike-guide
description: |
  가나다라마
---
Body
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "nike-guide", kMaxFrontmatter, 8);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    EXPECT_EQ(parsed.meta.description, "가나");
    EXPECT_FALSE(parsed.warnings.empty());
}

TEST(SkillFrontmatter, ToleratesUnknownKeysAndYamlComments) {
    const std::string content = R"(---
# comment
name: review
description: Review a change
unknown-field: whatever
allowed-tools: [read, write]
---
Body
)";
    const ymh::FrontmatterResult parsed =
        ymh::parse_skill_file(content, "review", kMaxFrontmatter, kMaxDescription);

    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    ASSERT_EQ(parsed.meta.allowed_tools.size(), 2U);
    EXPECT_EQ(parsed.meta.allowed_tools[0], "read");
    EXPECT_EQ(parsed.meta.allowed_tools[1], "write");
    EXPECT_FALSE(parsed.warnings.empty());
}

TEST(SkillNames, AcceptsUnderscoresAndDigits) {
    EXPECT_TRUE(ymh::is_valid_skill_name("improve_ut"));
    EXPECT_TRUE(ymh::is_valid_skill_name("git-release"));
    EXPECT_TRUE(ymh::is_valid_skill_name("3d-model"));
    EXPECT_FALSE(ymh::is_valid_skill_name(""));
    EXPECT_FALSE(ymh::is_valid_skill_name("Git Release"));
    EXPECT_FALSE(ymh::is_valid_skill_name("../escape"));
}

TEST(SkillDiscovery, FindsOpenCodeProjectTreesUnchanged) {
    TempWorkspace workspace;
    write_file(workspace.root / ".opencode" / "skills" / "improve_ut" / "SKILL.md",
               kOpenCodeStyleSkill);
    write_file(workspace.root / ".opencode" / "skills" / "teams" / "release" / "SKILL.md",
               "---\nname: Release\ndescription: Cut a release\n---\n\nRelease steps.\n");
    write_file(workspace.root / "opencode" / "skills" / "flat-skill.md",
               "description: A flat markdown skill\ntools: read\n\nFlat body.\n");

    LocalEnvironment environment{workspace.root};
    NullLogger       logger;
    SkillCatalogConfig config;
    config.workspace_trusted = true;

    SkillCatalog catalog{config, environment, ymh::workspace_skill_roots(workspace.root), logger};
    catalog.discover();

    const ymh::Skill* skill = catalog.find("improve_ut");
    ASSERT_NE(skill, nullptr);
    EXPECT_EQ(skill->meta.description,
              "Improve the code coverage of an existing Louvre/Nik project");
    EXPECT_EQ(skill->file.filename(), "SKILL.md");

    EXPECT_NE(catalog.find("release"), nullptr);
    EXPECT_NE(catalog.find("flat-skill"), nullptr);

    // A trusted workspace's project skills are visible to the model.
    bool visible = false;
    for (const ymh::Skill* listed : catalog.model_visible()) {
        visible = visible || listed->meta.name.value == "improve_ut";
    }
    EXPECT_TRUE(visible);
}

TEST(SkillDiscovery, ClaudeSkillWithBlockScalarDescriptionLoads) {
    TempWorkspace workspace;
    write_file(workspace.root / ".claude" / "skills" / "nike-guide" / "SKILL.md",
               R"(---
name: nike-guide
description: |
  Nike 프로젝트에 준비된 skill / subagent 전체 목록과
  각 항목의 용도를 정리한다.
---
Body
)");

    LocalEnvironment environment{workspace.root};
    NullLogger       logger;
    SkillCatalogConfig config;
    config.workspace_trusted = true;

    SkillCatalog catalog{config, environment, ymh::workspace_skill_roots(workspace.root), logger};
    catalog.discover();

    const ymh::Skill* skill = catalog.find("nike-guide");
    ASSERT_NE(skill, nullptr);
    EXPECT_EQ(skill->meta.description,
              "Nike 프로젝트에 준비된 skill / subagent 전체 목록과 각 항목의 용도를 정리한다.");
    EXPECT_EQ(skill->source, ymh::SkillSource::Claude);
}

TEST(SkillDiscovery, ClaudeSkillWithArgumentHintLoadsWithoutWarning) {
    TempWorkspace workspace;
    write_file(workspace.root / ".claude" / "skills" / "create_ut" / "SKILL.md",
               kClaudeCreateUtSkill);

    LocalEnvironment environment{workspace.root};
    NullLogger       logger;
    SkillCatalogConfig config;
    config.workspace_trusted = true;

    SkillCatalog catalog{config, environment, ymh::workspace_skill_roots(workspace.root), logger};
    catalog.discover();

    const ymh::Skill* skill = catalog.find("create_ut");
    ASSERT_NE(skill, nullptr);
    EXPECT_TRUE(catalog.warnings().empty());
    EXPECT_EQ(skill->source, ymh::SkillSource::Claude);
    EXPECT_EQ(skill->meta.argument_hint, "<module name or source directory>");
    EXPECT_NE(skill->meta.description.find("golden-file unit test"), std::string::npos);
    EXPECT_NE(catalog.index_section().find(
                  "create_ut (args: <module name or source directory>)"),
              std::string::npos);
}

TEST(SkillTool, AdvertisesOptionalArguments) {
    TempWorkspace      workspace;
    LocalEnvironment   environment{workspace.root};
    NullLogger         logger;
    SkillCatalogConfig config;
    auto catalog = std::make_shared<SkillCatalog>(
        config, environment, std::vector<ymh::SkillRoot>{}, logger);
    const auto tool = ymh::make_skill_tool(catalog);

    const ymh::ToolSchema schema = tool->schema();
    ASSERT_TRUE(schema.input_schema.contains("properties"));
    ASSERT_TRUE(schema.input_schema["properties"].contains("arguments"));
    EXPECT_EQ(schema.input_schema["properties"]["arguments"]["type"], "string");
    const auto& required = schema.input_schema["required"];
    ASSERT_EQ(required.size(), 1U);
    EXPECT_EQ(required[0], "name");
}

TEST(SkillDiscovery, UntrustedWorkspaceNeedsTheExposeFlag) {
    TempWorkspace workspace;
    write_file(workspace.root / ".opencode" / "skills" / "improve_ut" / "SKILL.md",
               kOpenCodeStyleSkill);

    LocalEnvironment environment{workspace.root};
    NullLogger       logger;

    {
        SkillCatalogConfig config;
        config.workspace_trusted = false;
        config.expose_workspace  = false;
        SkillCatalog catalog{config, environment, ymh::workspace_skill_roots(workspace.root),
                             logger};
        catalog.discover();
        EXPECT_EQ(catalog.find("improve_ut"), nullptr);
    }
    {
        SkillCatalogConfig config;
        config.workspace_trusted = false;
        config.expose_workspace  = true;
        SkillCatalog catalog{config, environment, ymh::workspace_skill_roots(workspace.root),
                             logger};
        catalog.discover();
        const ymh::Skill* skill = catalog.find("improve_ut");
        ASSERT_NE(skill, nullptr);
        EXPECT_EQ(skill->trust, SkillTrust::Untrusted);
        EXPECT_NE(catalog.find_model_visible("improve_ut"), nullptr);
    }
}

TEST(SkillConfig, RootsAndExposeAreGlobalLayerOnly) {
    TempWorkspace workspace;
    ymh::ConfigPaths paths;
    paths.global    = workspace.root / "global.jsonc";
    paths.workspace = workspace.root / ".ymh" / "config.jsonc";

    write_file(paths.global, R"({"skills": {"roots": ["./opencode/skills"],
                                            "expose_workspace": true}})");
    const ymh::Config config = ymh::load_config(paths);
    ASSERT_EQ(config.skills.roots.size(), 1U);
    EXPECT_TRUE(config.skills.expose_workspace);

    // A repository-shipped config must not whitelist its own instruction files.
    write_file(paths.workspace, R"({"skills": {"roots": ["./opencode/skills"]}})");
    EXPECT_THROW((void)ymh::load_config(paths), ymh::ConfigError);

    write_file(paths.workspace, R"({"skills": {"expose_workspace": true}})");
    EXPECT_THROW((void)ymh::load_config(paths), ymh::ConfigError);

    // A workspace `skills` section that does not name `roots` keeps the global
    // roots instead of clearing them.
    write_file(paths.workspace, R"({"skills": {"max_skills": 32}})");
    const ymh::Config merged = ymh::load_config(paths);
    ASSERT_EQ(merged.skills.roots.size(), 1U);
    EXPECT_EQ(merged.skills.max_skills, 32U);
}

} // namespace
