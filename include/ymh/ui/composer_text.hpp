#pragma once

// Composer text helpers for Claude Code-style input affordances:
//   * `@path` file mentions (completion + submission note)
//   * `!command` user shell mode
// Kept pure and header-visible so the key handlers and tests share one parser.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ymh::ui {

struct MentionQuery {
    std::size_t at = 0;    // byte offset of '@'
    std::size_t end = 0;   // byte offset of the cursor / query end
    std::string text;      // bytes after '@' up to the cursor
};

// The mention token being edited at `cursor`, or nullopt when the cursor is not
// in an `@path` token. A mention starts at the draft start or after whitespace.
[[nodiscard]] std::optional<MentionQuery> mention_query(std::string_view draft,
                                                        std::size_t      cursor);

// `@path`, quoted as `@"path with spaces"` when the path needs it.
[[nodiscard]] std::string format_mention(std::string_view path);

// Every distinct `@path`/`@"path"` token in `text`, in first-seen order.
[[nodiscard]] std::vector<std::string> extract_mentions(std::string_view text);

// Appends a permission-aware path-reference note. Never reads file contents.
[[nodiscard]] std::string append_mention_context(std::string                text,
                                                 const std::vector<std::string>& paths);

// The command after a leading `!` (shell mode), or nullopt when `text` is not a
// non-empty shell command.
[[nodiscard]] std::optional<std::string> shell_command(std::string_view text);

} // namespace ymh::ui
