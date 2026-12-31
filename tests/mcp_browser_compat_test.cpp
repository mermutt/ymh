#include <gtest/gtest.h>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ymh/agent/message.hpp"
#include "ymh/mcp/schema_translation.hpp"
#include "ymh/tools/tool.hpp"

namespace {

TEST(McpBrowserCompat, UnionTypeSchemasTranslateAndValidate) {
    const nlohmann::json input_schema = {
        {"type", "object"},
        {"properties",
         {{"code", {{"type", "string"}}},
          {"tab", {{"type", nlohmann::json::array({"integer", "string"})}}},
          {"tabs", {{"type", "array"},
                    {"items", {{"type", nlohmann::json::array({"integer", "string"})}}}}}}},
        {"required", nlohmann::json::array({"code"})},
        {"additionalProperties", false},
    };

    std::vector<std::string> notes;
    const auto translated = ymh::translate_mcp_schema(
        ymh::McpServerId{"browse"}, ymh::McpRemoteToolName{"execute"}, input_schema,
        4096, &notes);
    ASSERT_TRUE(translated.has_value());
    EXPECT_EQ(translated->name.value, "mcp.browse.execute");
    EXPECT_EQ(translated->input_schema["properties"]["tab"]["type"],
              nlohmann::json::array({"integer", "string"}));
    EXPECT_NO_THROW(ymh::validate_input_schema(translated->input_schema));

    EXPECT_TRUE(ymh::schema_validate(
        translated->input_schema,
        nlohmann::json{{"code", "await snapshot()"}, {"tab", 42}}));
    EXPECT_TRUE(ymh::schema_validate(
        translated->input_schema,
        nlohmann::json{{"code", "await snapshot()"},
                       {"tab", "work-mail"},
                       {"tabs", nlohmann::json::array({1, "work-mail"})}}));
    EXPECT_FALSE(ymh::schema_validate(
        translated->input_schema,
        nlohmann::json{{"code", "await snapshot()"}, {"tab", true}}));
    EXPECT_FALSE(ymh::schema_validate(
        translated->input_schema,
        nlohmann::json{{"code", "await snapshot()"},
                       {"tabs", nlohmann::json::array({true})}}));
}

TEST(McpBrowserCompat, UnsupportedUnionTypeIsRejected) {
    const nlohmann::json input_schema = {
        {"type", "object"},
        {"properties", {{"value", {{"type", nlohmann::json::array({"string", "null"})}}}}},
        {"additionalProperties", false},
    };
    const auto translated = ymh::translate_mcp_schema(
        ymh::McpServerId{"browse"}, ymh::McpRemoteToolName{"nullable"}, input_schema,
        4096, nullptr);
    EXPECT_FALSE(translated.has_value());
}

TEST(McpBrowserCompat, ImageBlocksAreProjectedToConversationImages) {
    const nlohmann::json content = nlohmann::json::array(
        {{{"type", "text"}, {"text", "{\"ok\":true}"}},
         {{"type", "image"},
          {"mimeType", "image/png"},
          {"data", "aGVsbG8="}},
         {{"type", "image"},
          {"mimeType", "application/octet-stream"},
          {"data", "aGVsbG8="}},
         {{"type", "image"},
          {"mime_type", "image/jpeg"},
          {"data", "dG9vLWxhcmdlLWRhdGE="}}});

    const std::vector<ymh::ContentBlock> images = ymh::project_mcp_images(content, 16);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images.front().kind, ymh::ContentBlockKind::Image);
    EXPECT_EQ(images.front().media_type, "image/png");
    EXPECT_EQ(images.front().data, "aGVsbG8=");

    const std::vector<ymh::ContentBlock> all = ymh::project_mcp_images(content, 1024);
    ASSERT_EQ(all.size(), 2u);
    EXPECT_EQ(all[1].media_type, "image/jpeg");
    EXPECT_EQ(all[1].data, "dG9vLWxhcmdlLWRhdGE=");
}

TEST(McpBrowserCompat, ResourceContentsAreProjectedToText) {
    ymh::McpResourceReadResult resource;
    ymh::McpResourceContent text;
    text.uri = "skill://browse/SKILL.md";
    text.mime_type = "text/markdown";
    text.text = "# Browse skill";
    text.has_text = true;
    resource.contents.push_back(text);

    ymh::McpResourceContent binary;
    binary.uri = "skill://browse/logo.png";
    binary.mime_type = "image/png";
    binary.blob_bytes = 42;
    resource.contents.push_back(binary);

    EXPECT_EQ(ymh::project_mcp_resource(resource),
              "# Browse skill\n[binary resource skill://browse/logo.png image/png 42 bytes]");
    EXPECT_EQ(ymh::project_mcp_resource(ymh::McpResourceReadResult{}),
              "resource returned no content");
}

} // namespace
