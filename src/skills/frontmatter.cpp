#include "ymh/skills/frontmatter.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace ymh {
namespace {

constexpr std::string_view kFence = "---";

std::string trim(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t' ||
                                   text[begin] == '\n' || text[begin] == '\r')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\n' || text[end - 1] == '\r')) {
        --end;
    }
    return std::string{text.substr(begin, end - begin)};
}

std::string normalize_line_endings(std::string_view content) {
    std::string out;
    out.reserve(content.size());
    for (std::size_t index = 0; index < content.size(); ++index) {
        const char c = content[index];
        if (c == '\r') {
            if (index + 1 < content.size() && content[index + 1] == '\n') {
                continue;
            }
            out.push_back('\n');
            continue;
        }
        out.push_back(c);
    }
    return out;
}

std::string strip_bom(std::string text) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    return text;
}

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        const std::size_t end = text.find('\n', begin);
        if (end == std::string_view::npos) {
            lines.push_back(text.substr(begin));
            break;
        }
        lines.push_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return lines;
}

bool is_key_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool is_indented(std::string_view line) {
    return !line.empty() && (line.front() == ' ' || line.front() == '\t');
}

bool is_key(std::string_view key) {
    return !key.empty() && std::all_of(key.begin(), key.end(), is_key_char);
}

// Frontmatter keys OpenCode understands but ymh does not interpret. They are
// accepted and ignored so an OpenCode skill loads unchanged.
bool is_ignored_compat_key(std::string_view key) {
    static constexpr std::string_view kIgnored[] = {
        "metadata", "compatibility", "disable-model-invocation", "agent",
        "mode",     "temperature",   "top_p",           "top-p",
        "top_k",    "reasoning-effort"};
    return std::find(std::begin(kIgnored), std::end(kIgnored), key) !=
           std::end(kIgnored);
}

struct BlockScalarHeader {
    bool literal = true;  // '|' vs '>'
    bool strip   = false; // '-'
    bool keep    = false; // '+'
    int  indent  = 0;     // explicit indentation indicator, 0 = auto
};

std::optional<BlockScalarHeader> parse_block_scalar_header(std::string_view value) {
    const std::string trimmed = trim(value);
    if (trimmed.empty() || (trimmed.front() != '|' && trimmed.front() != '>')) {
        return std::nullopt;
    }
    BlockScalarHeader header;
    header.literal = trimmed.front() == '|';
    std::size_t index = 1;
    while (index < trimmed.size()) {
        const char c = trimmed[index];
        if (c == '+') {
            if (header.strip) {
                return std::nullopt;
            }
            header.keep = true;
            ++index;
        } else if (c == '-') {
            if (header.keep) {
                return std::nullopt;
            }
            header.strip = true;
            ++index;
        } else if (c >= '1' && c <= '9' && header.indent == 0) {
            header.indent = c - '0';
            ++index;
        } else {
            break;
        }
    }
    while (index < trimmed.size() &&
           (trimmed[index] == ' ' || trimmed[index] == '\t')) {
        ++index;
    }
    if (index < trimmed.size() && trimmed[index] != '#') {
        return std::nullopt;
    }
    return header;
}

std::size_t leading_indent(std::string_view line) {
    std::size_t index = 0;
    while (index < line.size() && (line[index] == ' ' || line[index] == '\t')) {
        ++index;
    }
    return index;
}

// A skill `description` is a single index line, so literal (`|`) and folded
// (`>`) block scalars are normalized the same way: line wrapping becomes one
// space. This is what the round-trip through the model actually needs.
std::string fold_whitespace(std::string_view text) {
    std::string out;
    bool        pending_space = false;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!out.empty()) {
                pending_space = true;
            }
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(c);
    }
    return out;
}

// Reads a `|` / `>` block starting at `begin`. `next` is set to the first line
// after the block; blank lines belong to the block until a non-indented line.
std::string read_block_scalar(const std::vector<std::string_view>& lines,
                              std::size_t begin, std::size_t end,
                              const BlockScalarHeader& header, std::size_t& next) {
    std::size_t indent = static_cast<std::size_t>(header.indent);
    if (indent == 0) {
        for (std::size_t index = begin; index < end; ++index) {
            if (trim(lines[index]).empty()) {
                continue;
            }
            if (!is_indented(lines[index])) {
                break;
            }
            const std::size_t candidate = leading_indent(lines[index]);
            indent = indent == 0 ? candidate : std::min(indent, candidate);
        }
    }

    std::vector<std::string> content;
    std::size_t              index = begin;
    for (; index < end; ++index) {
        const std::string_view raw = lines[index];
        if (!trim(raw).empty() && !is_indented(raw)) {
            break;
        }
        if (trim(raw).empty()) {
            content.emplace_back();
            continue;
        }
        std::size_t cut = 0;
        while (cut < raw.size() && cut < indent &&
               (raw[cut] == ' ' || raw[cut] == '\t')) {
            ++cut;
        }
        content.emplace_back(raw.substr(cut));
    }
    next = index;

    std::string out;
    if (header.literal) {
        for (std::size_t line = 0; line < content.size(); ++line) {
            if (line != 0) {
                out.push_back('\n');
            }
            out += content[line];
        }
    } else {
        bool previous_nonempty = false;
        for (const std::string& line : content) {
            if (line.empty()) {
                out.push_back('\n');
                previous_nonempty = false;
                continue;
            }
            if (previous_nonempty) {
                out.push_back(' ');
            }
            out += line;
            previous_nonempty = true;
        }
    }

    if (header.strip) {
        while (!out.empty() && out.back() == '\n') {
            out.pop_back();
        }
    } else if (!header.keep) {
        while (!out.empty() && out.back() == '\n') {
            out.pop_back();
        }
        if (!out.empty()) {
            out.push_back('\n');
        }
    }
    return out;
}

bool parse_scalar(std::string_view raw, std::string& out) {
    const std::string trimmed = trim(raw);
    if (trimmed.empty()) {
        out.clear();
        return true;
    }
    const char first = trimmed.front();
    if (first == '[' || first == '{') {
        return false;
    }
    if (first == '"' || first == '\'') {
        if (trimmed.size() < 2 || trimmed.back() != first) {
            return false;
        }
        out = trimmed.substr(1, trimmed.size() - 2);
        return true;
    }
    out = trimmed;
    return true;
}

bool split_flow_items(std::string_view inner, std::vector<std::string>& items) {
    items.clear();
    std::size_t index = 0;
    while (index < inner.size()) {
        while (index < inner.size() &&
               (inner[index] == ' ' || inner[index] == '\t' || inner[index] == ',')) {
            ++index;
        }
        if (index >= inner.size()) {
            break;
        }
        const char quote = (inner[index] == '"' || inner[index] == '\'') ? inner[index] : '\0';
        const std::size_t begin = index;
        if (quote != '\0') {
            ++index;
            while (index < inner.size() && inner[index] != quote) {
                ++index;
            }
            if (index >= inner.size()) {
                return false;
            }
            ++index;
        }
        while (index < inner.size() && inner[index] != ',') {
            ++index;
        }
        const std::string item = trim(inner.substr(begin, index - begin));
        std::string       parsed;
        if (!parse_scalar(item, parsed)) {
            return false;
        }
        items.push_back(std::move(parsed));
    }
    return true;
}

bool parse_flow_sequence(std::string_view raw, std::vector<std::string>& items) {
    const std::string trimmed = trim(raw);
    if (trimmed.size() < 2 || trimmed.front() != '[' || trimmed.back() != ']') {
        return false;
    }
    return split_flow_items(std::string_view{trimmed}.substr(1, trimmed.size() - 2), items);
}

bool split_comma_list(std::string_view raw, std::vector<std::string>& items) {
    std::size_t begin = 0;
    while (begin <= raw.size()) {
        const std::size_t end = raw.find(',', begin);
        const std::string_view piece =
            raw.substr(begin, end == std::string_view::npos ? std::string_view::npos
                                                            : end - begin);
        std::string value;
        if (!parse_scalar(piece, value)) {
            return false;
        }
        if (!value.empty()) {
            items.push_back(std::move(value));
        }
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    return true;
}

// `allowed-tools: [read, write]` (ymh) and `tools: bash, read, write, edit`
// (OpenCode / Claude agent files) both describe an advisory tool list.
bool parse_string_list(std::string_view raw, std::vector<std::string>& items) {
    const std::string trimmed = trim(raw);
    if (!trimmed.empty() && trimmed.front() == '[') {
        return parse_flow_sequence(raw, items);
    }
    return split_comma_list(raw, items);
}

std::string truncate_description(std::string description, std::size_t max_bytes) {
    if (description.size() <= max_bytes) {
        return description;
    }
    // Never cut a UTF-8 sequence in half: the work skill descriptions are
    // Korean, so a raw byte slice can leave invalid text in the index.
    std::size_t cut = max_bytes;
    while (cut > 0 && cut < description.size() &&
           (static_cast<unsigned char>(description[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    std::string truncated = description.substr(0, cut);
    const std::size_t space = truncated.find_last_of(" \t\n");
    if (space != std::string::npos && space > 0) {
        truncated.resize(space);
    }
    while (!truncated.empty() &&
           (truncated.back() == ' ' || truncated.back() == '\t' ||
            truncated.back() == '\n')) {
        truncated.pop_back();
    }
    return truncated;
}

} // namespace

FrontmatterResult parse_skill_file(std::string_view content,
                                   std::string_view expected_name,
                                   std::size_t max_frontmatter_bytes,
                                   std::size_t max_description_bytes) {
    FrontmatterResult result;
    const std::string normalized = normalize_line_endings(strip_bom(std::string{content}));
    const std::vector<std::string_view> lines = split_lines(normalized);

    // Leading blank lines are tolerated. A `---` fence is the canonical form;
    // an unfenced `key: value` header is accepted for OpenCode/Claude skills
    // that were written without one.
    std::size_t start = 0;
    while (start < lines.size() && trim(lines[start]).empty()) {
        ++start;
    }
    if (start == lines.size()) {
        result.error = "empty SKILL.md";
        return result;
    }

    const bool fenced = trim(lines[start]) == kFence;
    std::size_t header_begin = start;
    std::size_t header_end   = lines.size();
    std::size_t body_begin   = lines.size();
    std::size_t region_bytes = 0;

    if (fenced) {
        header_begin = start + 1;
        bool closed = false;
        for (std::size_t index = header_begin; index < lines.size(); ++index) {
            region_bytes += lines[index].size() + 1;
            if (region_bytes > max_frontmatter_bytes) {
                result.error = "frontmatter exceeds max_frontmatter_bytes";
                return result;
            }
            // A `---` inside a block scalar is content, so only an
            // unindented fence closes the frontmatter.
            if (!is_indented(lines[index]) && trim(lines[index]) == kFence) {
                header_end = index;
                body_begin = index + 1;
                closed     = true;
                break;
            }
        }
        if (!closed) {
            result.error = "missing closing '---' fence";
            return result;
        }
    } else {
        // Accept a bare header block. A line only belongs to the header while it
        // is `key: value` or an indented continuation; the first other line
        // starts the body. At least `name` or `description` must be present so
        // ordinary prose is never mistaken for frontmatter.
        std::size_t index = header_begin;
        bool        saw_header_key = false;
        bool        in_block_scalar = false;
        while (index < lines.size()) {
            const std::string_view raw = lines[index];
            if (in_block_scalar) {
                // A block scalar owns every indented line and blank line until
                // a non-indented line ends it; that line may be another key or
                // the start of the body.
                if (trim(raw).empty() || is_indented(raw)) {
                    ++index;
                    continue;
                }
                in_block_scalar = false;
            }
            if (trim(raw).empty()) {
                break;
            }
            if (is_indented(raw)) {
                ++index;
                continue;
            }
            const std::string line = trim(raw);
            if (line.front() == '#') {
                break;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos) {
                break;
            }
            const std::string key = trim(std::string_view{line}.substr(0, colon));
            if (!is_key(key)) {
                break;
            }
            if (key == "name" || key == "description") {
                saw_header_key = true;
            }
            if (parse_block_scalar_header(std::string_view{line}.substr(colon + 1))
                    .has_value()) {
                in_block_scalar = true;
            }
            ++index;
        }
        if (!saw_header_key) {
            result.error =
                "missing required field 'description' (add frontmatter or a leading "
                "'description:' line)";
            return result;
        }
        header_end = index;
        body_begin = index;
        for (std::size_t i = header_begin; i < header_end; ++i) {
            region_bytes += lines[i].size() + 1;
        }
        if (region_bytes > max_frontmatter_bytes) {
            result.error = "frontmatter exceeds max_frontmatter_bytes";
            return result;
        }
    }

    bool has_description = false;
    std::string frontmatter_name;
    bool has_name_line = false;
    std::vector<std::string> seen_keys;
    std::uint32_t version = 1;
    std::vector<std::string> allowed_tools;
    std::vector<std::string> tags;
    std::string license;
    std::string model;
    std::string argument_hint;

    const auto assign_value = [&](const std::string& key, std::string scalar) -> bool {
        if (key == "allowed-tools" || key == "tools") {
            return parse_string_list(scalar, allowed_tools);
        }
        if (key == "tags") {
            return parse_string_list(scalar, tags);
        }
        if (key == "argument-hint") {
            argument_hint = std::move(scalar);
            return true;
        }
        if (is_ignored_compat_key(key)) {
            return true;
        }
        if (key == "name") {
            if (!scalar.empty()) {
                frontmatter_name = std::move(scalar);
                has_name_line   = true;
            }
        } else if (key == "description") {
            result.meta.description = std::move(scalar);
            has_description = true;
        } else if (key == "version") {
            const std::string trimmed = trim(scalar);
            std::uint32_t parsed = 0;
            const char* begin = trimmed.data();
            const char* end = begin + trimmed.size();
            const auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec != std::errc{} || ptr != end) {
                return false;
            }
            version = parsed;
        } else if (key == "license") {
            license = std::move(scalar);
        } else if (key == "model") {
            model = std::move(scalar);
        }
        return true;
    };

    const auto assign = [&](const std::string& key, std::string_view raw) -> bool {
        if (key == "allowed-tools" || key == "tools" || key == "tags") {
            return assign_value(key, trim(raw));
        }
        if (key == "argument-hint") {
            // Claude Code writes hints such as
            // `[pr-number] (omit = pre-PR local diff review)`, which starts
            // with `[` but is not a YAML flow sequence. Keep the plain text
            // when the scalar parser rejects the leading bracket.
            std::string scalar;
            if (!parse_scalar(raw, scalar)) {
                scalar = trim(raw);
            }
            return assign_value(key, std::move(scalar));
        }
        if (is_ignored_compat_key(key)) {
            return true;
        }
        std::string scalar;
        if (!parse_scalar(raw, scalar)) {
            return false;
        }
        return assign_value(key, std::move(scalar));
    };

    std::size_t index = header_begin;
    while (index < header_end) {
        const std::string_view raw = lines[index];
        if (trim(raw).empty()) {
            ++index;
            continue;
        }
        // Nested YAML (`metadata:` children) is preserved only as ignored text;
        // the subset parser does not interpret it.
        if (is_indented(raw)) {
            ++index;
            continue;
        }
        const std::string line = trim(raw);
        if (line.front() == '#') {
            ++index;
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) {
            result.error = "expected 'key: value'";
            return result;
        }
        const std::string key = trim(std::string_view{line}.substr(0, colon));
        if (!is_key(key)) {
            result.error = "invalid key";
            return result;
        }
        static constexpr std::string_view kKnownKeys[] = {
            "name", "description", "version", "allowed-tools", "tools", "tags", "license",
            "model", "argument-hint"};
        const bool known =
            std::find(std::begin(kKnownKeys), std::end(kKnownKeys), key) !=
            std::end(kKnownKeys);
        if (!known && !is_ignored_compat_key(key)) {
            result.warnings.push_back("ignored unknown frontmatter key '" + key + "'");
            ++index;
            continue;
        }
        if (std::find(seen_keys.begin(), seen_keys.end(), key) != seen_keys.end()) {
            result.warnings.push_back("ignored duplicate frontmatter key '" + key + "'");
            ++index;
            continue;
        }
        seen_keys.push_back(key);
        const std::string_view raw_value = std::string_view{line}.substr(colon + 1);
        const std::string trimmed_raw = trim(raw_value);
        if (const std::optional<BlockScalarHeader> block =
                parse_block_scalar_header(trimmed_raw);
            block.has_value()) {
            std::size_t next = index + 1;
            std::string scalar =
                read_block_scalar(lines, index + 1, header_end, *block, next);
            if (key == "description") {
                scalar = fold_whitespace(scalar);
            } else if (key == "name" || key == "license" || key == "model" ||
                       key == "argument-hint") {
                scalar = fold_whitespace(scalar);
            }
            if (!assign_value(key, std::move(scalar))) {
                result.error = "invalid value for '" + key + "'";
                return result;
            }
            index = next;
            continue;
        }
        if (!trimmed_raw.empty() &&
            (trimmed_raw.front() == '&' || trimmed_raw.front() == '*' ||
             trimmed_raw.front() == '!')) {
            result.error = "unsupported construct";
            return result;
        }
        if (!assign(key, raw_value)) {
            result.error = "invalid value for '" + key + "'";
            return result;
        }
        ++index;
    }

    // OpenCode derives the skill id from the path; the frontmatter `name` is a
    // display label. ymh keeps the directory basename as the addressable id so
    // an existing skill tree (including `improve_ut`) loads unchanged.
    const std::string id = std::string{expected_name};
    if (!is_valid_skill_name(id)) {
        result.error = "invalid skill directory name '" + id + "'";
        return result;
    }
    result.meta.name.value = id;
    if (has_name_line && frontmatter_name != id) {
        result.meta.display_name = frontmatter_name;
        result.warnings.push_back("frontmatter name '" + frontmatter_name +
                                  "' differs from directory '" + id +
                                  "'; using the directory name as the skill id");
    }
    if (!has_description || result.meta.description.empty()) {
        result.error = "missing required field 'description'";
        return result;
    }

    if (result.meta.description.size() > max_description_bytes) {
        result.meta.description = truncate_description(result.meta.description, max_description_bytes);
        result.warnings.push_back("description truncated to " +
                                  std::to_string(max_description_bytes) + " bytes");
    }
    result.meta.version = version;
    result.meta.allowed_tools = std::move(allowed_tools);
    result.meta.tags = std::move(tags);
    result.meta.license = std::move(license);
    result.meta.model = std::move(model);
    result.meta.argument_hint = std::move(argument_hint);

    std::string body;
    for (std::size_t index = body_begin; index < lines.size(); ++index) {
        if (index != body_begin) {
            body.push_back('\n');
        }
        body.append(lines[index]);
    }
    while (!body.empty() && body.front() == '\n') {
        body.erase(0, 1);
    }
    while (!body.empty() && body.back() == '\n') {
        body.pop_back();
    }
    if (!body.empty()) {
        body.push_back('\n');
    }
    result.body = std::move(body);
    return result;
}

} // namespace ymh
