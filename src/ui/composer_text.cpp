#include "ymh/ui/composer_text.hpp"

#include <cctype>
#include <unordered_set>

namespace ymh::ui {
namespace {

bool is_space(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

bool has_space(std::string_view text) {
    for (const char c : text) {
        if (is_space(c)) {
            return true;
        }
    }
    return false;
}

bool is_mention_stop(char c) {
    return c == ',' || c == ';' || c == ')' || c == ']' || c == '}';
}

bool needs_quotes(std::string_view path) {
    if (path.empty()) {
        return false;
    }
    for (const char c : path) {
        if (is_space(c) || c == '"' || c == '\'') {
            return true;
        }
    }
    return false;
}

} // namespace

std::optional<MentionQuery> mention_query(std::string_view draft, std::size_t cursor) {
    if (cursor > draft.size()) {
        cursor = draft.size();
    }
    if (cursor == 0) {
        return std::nullopt;
    }
    std::size_t at = std::string_view::npos;
    for (std::size_t index = cursor; index > 0; --index) {
        const char c = draft[index - 1];
        if (c == '@') {
            at = index - 1;
            break;
        }
        if (is_space(c)) {
            return std::nullopt;
        }
    }
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    if (at != 0 && !is_space(draft[at - 1])) {
        return std::nullopt;
    }
    std::size_t begin = at + 1;
    if (begin < cursor && draft[begin] == '"') {
        ++begin;
        // A closed quote means the mention is already complete.
        for (std::size_t index = begin; index < cursor; ++index) {
            if (draft[index] == '"') {
                return std::nullopt;
            }
        }
    }
    std::string text{draft.substr(begin, cursor - begin)};
    if (has_space(text)) {
        return std::nullopt;
    }
    return MentionQuery{at, cursor, std::move(text)};
}

std::string format_mention(std::string_view path) {
    if (needs_quotes(path)) {
        return "@\"" + std::string{path} + "\"";
    }
    return "@" + std::string{path};
}

std::vector<std::string> extract_mentions(std::string_view text) {
    std::vector<std::string>    paths;
    std::unordered_set<std::string> seen;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] != '@') {
            continue;
        }
        if (index != 0 && !is_space(text[index - 1])) {
            continue;
        }
        std::size_t begin = index + 1;
        if (begin >= text.size()) {
            break;
        }
        std::string path;
        if (text[begin] == '"') {
            const std::size_t close = text.find('"', begin + 1);
            if (close == std::string_view::npos) {
                break;
            }
            path = std::string{text.substr(begin + 1, close - begin - 1)};
            index = close;
        } else {
            std::size_t end = begin;
            while (end < text.size() && !is_space(text[end])) {
                ++end;
            }
            while (end > begin && is_mention_stop(text[end - 1])) {
                --end;
            }
            path = std::string{text.substr(begin, end - begin)};
            index = end == 0 ? index : end - 1;
        }
        if (path.empty()) {
            continue;
        }
        if (seen.insert(path).second) {
            paths.push_back(std::move(path));
        }
    }
    return paths;
}

std::string append_mention_context(std::string text, const std::vector<std::string>& paths) {
    if (paths.empty()) {
        return text;
    }
    if (!text.empty() && text.back() != '\n') {
        text += '\n';
    }
    text += "\nReferenced paths (use your file tools to inspect them):\n";
    for (const std::string& path : paths) {
        text += "- " + path + "\n";
    }
    return text;
}

std::optional<std::string> shell_command(std::string_view text) {
    if (text.size() < 2 || text.front() != '!') {
        return std::nullopt;
    }
    std::size_t begin = 1;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    if (begin >= text.size()) {
        return std::nullopt;
    }
    return std::string{text.substr(begin)};
}

} // namespace ymh::ui
