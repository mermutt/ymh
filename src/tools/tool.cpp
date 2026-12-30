#include "ymh/tools/tool.hpp"

#include "ymh/core/text.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ymh {
namespace {

constexpr std::string_view kSchemaKeywords[] = {
    "type", "description", "enum", "default", "items",
    "properties", "required", "additionalProperties",
};

// Reserved for the serialized envelope and the retention notice so the
// escaping-aware retainer budget leaves room for both (40-D6, 40-I6).
constexpr std::size_t kToolResultEnvelopeHeadroom = 4096;

std::size_t retention_budget(std::size_t max_bytes) noexcept {
    if (max_bytes > kToolResultEnvelopeHeadroom) {
        return max_bytes - kToolResultEnvelopeHeadroom;
    }
    return std::max<std::size_t>(1, max_bytes / 2);
}

bool is_allowed_keyword(std::string_view key) {
    return std::find(std::begin(kSchemaKeywords), std::end(kSchemaKeywords), key) !=
           std::end(kSchemaKeywords);
}

bool is_scalar(const nlohmann::json& value) {
    return value.is_string() || value.is_number() || value.is_boolean();
}

bool collect_schema_types(const nlohmann::json& node, std::vector<std::string>& types) {
    const auto valid_type = [](std::string_view type) {
        static const std::string_view allowed[] = {"object", "string", "integer",
                                                   "number", "boolean", "array"};
        return std::find(std::begin(allowed), std::end(allowed), type) !=
               std::end(allowed);
    };
    if (node.is_string()) {
        const std::string type = node.get<std::string>();
        if (!valid_type(type)) {
            return false;
        }
        types.push_back(type);
        return true;
    }
    if (!node.is_array() || node.empty()) {
        return false;
    }
    for (const auto& element : node) {
        if (!element.is_string()) {
            return false;
        }
        const std::string type = element.get<std::string>();
        if (!valid_type(type)) {
            return false;
        }
        types.push_back(type);
    }
    return true;
}

bool contains_type(const std::vector<std::string>& types, std::string_view type) {
    return std::find(types.begin(), types.end(), type) != types.end();
}

void validate_subschema(const nlohmann::json& schema) {
    if (!schema.is_object()) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "subschema must be an object"};
    }
    for (const auto& [key, value] : schema.items()) {
        (void)value;
        if (!is_allowed_keyword(key)) {
            throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                    "unsupported schema keyword: " + key};
        }
    }
    if (!schema.contains("type")) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "subschema requires a string or array type"};
    }
    std::vector<std::string> types;
    if (!collect_schema_types(schema["type"], types)) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "unsupported schema type"};
    }
    if (schema.contains("enum")) {
        if (!schema["enum"].is_array()) {
            throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                    "enum must be an array"};
        }
        for (const auto& value : schema["enum"]) {
            if (!is_scalar(value)) {
                throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                        "enum values must be scalars"};
            }
        }
    }
    if (schema.contains("default") && !is_scalar(schema["default"])) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "default must be a scalar"};
    }
    if (contains_type(types, "object")) {
        if (!schema.contains("additionalProperties") ||
            schema["additionalProperties"] != false) {
            throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                    "object schemas require additionalProperties=false"};
        }
        if (!schema.contains("properties") || !schema["properties"].is_object()) {
            throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                    "object schemas require properties"};
        }
        for (const auto& [name, sub] : schema["properties"].items()) {
            (void)name;
            validate_subschema(sub);
        }
    }
    if (contains_type(types, "array")) {
        if (!schema.contains("items")) {
            throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                    "array schemas require items"};
        }
        validate_subschema(schema["items"]);
    }
}

bool value_matches(const nlohmann::json& schema, const nlohmann::json& value);

bool object_matches(const nlohmann::json& schema, const nlohmann::json& value) {
    if (!value.is_object()) {
        return false;
    }
    if (schema.contains("required")) {
        for (const auto& required : schema["required"]) {
            if (!required.is_string() || !value.contains(required.get<std::string>())) {
                return false;
            }
        }
    }
    const nlohmann::json& properties = schema.at("properties");
    for (const auto& [key, item] : value.items()) {
        if (!properties.contains(key)) {
            if (schema.contains("additionalProperties") &&
                schema["additionalProperties"] == false) {
                return false;
            }
            continue;
        }
        if (!value_matches(properties.at(key), item)) {
            return false;
        }
    }
    return true;
}

bool value_matches(const nlohmann::json& schema, const nlohmann::json& value) {
    std::vector<std::string> types;
    if (!collect_schema_types(schema.at("type"), types)) {
        return false;
    }
    bool matches = false;
    for (const std::string& type : types) {
        if (type == "string") {
            matches = value.is_string();
        } else if (type == "integer") {
            matches = value.is_number_integer();
        } else if (type == "number") {
            matches = value.is_number();
        } else if (type == "boolean") {
            matches = value.is_boolean();
        } else if (type == "array") {
            matches = value.is_array();
            if (matches) {
                for (const auto& item : value) {
                    if (!value_matches(schema.at("items"), item)) {
                        matches = false;
                        break;
                    }
                }
            }
        } else if (type == "object") {
            matches = object_matches(schema, value);
        }
        if (matches) {
            break;
        }
    }
    if (!matches) {
        return false;
    }
    if (schema.contains("enum")) {
        bool found = false;
        for (const auto& allowed : schema["enum"]) {
            if (allowed == value) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

} // namespace

bool is_valid_tool_name(std::string_view name) noexcept {
    const auto segment_char = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    if (name.empty() || !(name.front() >= 'a' && name.front() <= 'z')) {
        return false;
    }
    std::size_t i = 1;
    while (i < name.size() && name[i] != '.') {
        if (!segment_char(name[i])) {
            return false;
        }
        ++i;
    }
    while (i < name.size()) {
        ++i;
        if (i >= name.size()) {
            return false;
        }
        const std::size_t start = i;
        while (i < name.size() && name[i] != '.') {
            if (!segment_char(name[i])) {
                return false;
            }
            ++i;
        }
        if (i == start) {
            return false;
        }
    }
    return true;
}

void validate_input_schema(const nlohmann::json& schema) {
    if (!schema.is_object()) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "input_schema must be an object"};
    }
    if (!schema.contains("type") || schema["type"] != "object") {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "input_schema type must be \"object\""};
    }
    if (!schema.contains("additionalProperties") ||
        schema["additionalProperties"] != false) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "input_schema requires additionalProperties=false"};
    }
    if (!schema.contains("properties") || !schema["properties"].is_object()) {
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "input_schema requires a properties object"};
    }
    if (schema.contains("required")) {
        if (!schema["required"].is_array()) {
            throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                    "required must be an array"};
        }
        for (const auto& name : schema["required"]) {
            if (!name.is_string() ||
                !schema["properties"].contains(name.get<std::string>())) {
                throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                        "required names must be declared properties"};
            }
        }
    }
    for (const auto& [key, value] : schema.items()) {
        (void)value;
        if (key == "type" || key == "properties" || key == "required" ||
            key == "additionalProperties" || key == "description") {
            continue;
        }
        throw ToolRegistryError{ToolRegistryErrorCode::InvalidSchema,
                                "unsupported schema keyword: " + key};
    }
    for (const auto& [name, sub] : schema["properties"].items()) {
        (void)name;
        validate_subschema(sub);
    }
}

bool schema_validate(const nlohmann::json& schema, const nlohmann::json& arguments) {
    if (!arguments.is_object()) {
        return false;
    }
    if (schema.value("type", std::string{}) != "object") {
        return false;
    }
    return object_matches(schema, arguments);
}

void append_sandbox_markers(ToolResult& result, const SandboxFacts& facts) {
    const std::string mode = facts.mode == SandboxMode::ReadOnly
                                 ? "read-only"
                                 : facts.mode == SandboxMode::WorkspaceWrite
                                       ? "workspace-write"
                                       : "danger-full-access";
    if (facts.denied) {
        result.output += "\n[sandbox: file access denied under " + mode + " mode]";
        result.output +=
            "\n[sandbox: escalation available \u2014 retry this exact command once with "
            "sandbox_permissions (the narrowest wider mode that suffices) + justification; "
            "the approval prompt asks the user]";
    } else if (facts.runner_failure) {
        result.output +=
            "\n[sandbox: the sandbox runner itself failed under " + mode +
            " mode \u2014 the command did not run; this is a sandbox problem, not a "
            "command failure]";
    }
}

void retain_tool_result(ToolResult& result, std::size_t max_bytes) {
    result.output = sanitize_utf8(result.output);
    if (result.error.has_value()) {
        result.error = sanitize_utf8(*result.error);
    }
    const bool input_truncated = result.truncated;

    TextRetainer retainer(TextRetentionStrategy::HeadTail, retention_budget(max_bytes));
    (void)retainer.push(std::as_bytes(std::span(result.output)));
    const RetainedText retained = retainer.finish();

    std::string output = retained.text;
    if (retained.omitted.kind != OmittedKind::None) {
        RetentionNotice notice;
        notice.omitted        = retained.omitted;
        notice.omitted_labels = {"bytes"};
        const std::string clause = format_retention_notice(notice, {});
        if (!clause.empty()) {
            output += "\n\n";
            output += clause;
        }
    }

    if (retained.omitted.kind == OmittedKind::Exact) {
        result.omitted_kind  = OmittedKind::Exact;
        result.omitted_count = retained.omitted.count;
    } else if (input_truncated) {
        // 40-I7: a tool/ring truncation with no exact retainer count is Unknown.
        result.omitted_kind  = OmittedKind::Unknown;
        result.omitted_count = 0;
    } else {
        result.omitted_kind  = OmittedKind::None;
        result.omitted_count = 0;
    }
    result.truncated = result.omitted_kind != OmittedKind::None;
    result.output    = std::move(output);
}

} // namespace ymh
