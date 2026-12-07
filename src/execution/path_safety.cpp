#include "ymh/execution/path_safety.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <unistd.h>

namespace ymh {
namespace {

bool metadata_file_name(std::string_view name) {
    static constexpr std::array<std::string_view, 23> kFiles = {
        "HEAD",             "ORIG_HEAD",        "FETCH_HEAD",     "MERGE_HEAD",
        "CHERRY_PICK_HEAD", "REVERT_HEAD",      "REBASE_HEAD",    "BISECT_HEAD",
        "AUTO_MERGE",       "NOTES_MERGE_HEAD", "packed-refs",    "index",
        "shallow",          "description",      "COMMIT_EDITMSG", "MERGE_MSG",
        "SQUASH_MSG",       "TAG_EDITMSG",      "NOTES_EDITMSG",  "NOTES_MERGE_MSG",
        "commondir",        "gitdir",           "locked"};
    return std::any_of(std::begin(kFiles), std::end(kFiles),
                       [&](std::string_view candidate) { return name == candidate; });
}

bool metadata_directory(std::string_view name) {
    static constexpr std::array<std::string_view, 7> kDirectories = {
        "refs", "logs", "rebase-merge", "rebase-apply", "sequencer", "info", "worktrees"};
    return std::any_of(std::begin(kDirectories), std::end(kDirectories),
                       [&](std::string_view candidate) { return name == candidate; });
}

bool readable_git_tail(const std::vector<std::string>& tail) {
    if (tail.empty()) {
        return false;
    }
    if (tail.size() == 1) {
        return metadata_file_name(tail.front());
    }
    if (!metadata_directory(tail.front())) {
        return false;
    }
    if (tail.front() != "worktrees") {
        return true;
    }
    // A linked worktree's private metadata: only the leaf files that carry the
    // worktree's HEAD/index/link, never its config.worktree.
    return tail.size() == 3 && metadata_file_name(tail.back()) &&
           tail.back() != "config.worktree";
}

} // namespace

const std::filesystem::path& canonical_tmp_root() {
    static const std::filesystem::path root = [] {
        std::error_code error;
        std::filesystem::path canonical =
            std::filesystem::weakly_canonical(std::filesystem::path{"/tmp"}, error);
        if (error || canonical.empty()) {
            return std::filesystem::path{};
        }
        if (!std::filesystem::is_directory(canonical, error) || error) {
            return std::filesystem::path{};
        }
        return canonical;
    }();
    return root;
}

bool path_is_under_tmp_root(const std::filesystem::path& canonical_tmp_root,
                            const std::filesystem::path& candidate) {
    if (canonical_tmp_root.empty() || !candidate.is_absolute()) {
        return false;
    }
    for (const std::filesystem::path& component : candidate) {
        if (component == "..") {
            return false;
        }
    }
    const std::filesystem::path root = canonical_tmp_root.lexically_normal();
    const std::filesystem::path target = candidate.lexically_normal();
    if (!root.is_absolute() || target == root) {
        return false;
    }
    auto root_it = root.begin();
    auto target_it = target.begin();
    for (; root_it != root.end(); ++root_it, ++target_it) {
        if (target_it == target.end() || *root_it != *target_it) {
            return false;
        }
    }
    for (; target_it != target.end(); ++target_it) {
        if (!target_it->empty() && *target_it != ".") {
            return true;
        }
    }
    return false;
}

bool path_is_protected(const std::filesystem::path& canonical_root,
                       const std::filesystem::path& candidate) {
    const std::filesystem::path root = canonical_root.lexically_normal();
    const std::filesystem::path target = candidate.lexically_normal();
    if (!root.is_absolute() || !target.is_absolute()) {
        return false;
    }
    const std::filesystem::path relative = target.lexically_relative(root);
    if (relative.empty() || relative.is_absolute()) {
        return false;
    }
    bool first = true;
    for (const std::filesystem::path& component : relative) {
        if (first && component == "..") {
            return false;
        }
        // `.git` is a persistent-code-execution surface at any depth. `.ymh`
        // is ymh's own state only at the workspace root; a nested project's
        // `.ymh` directory is ordinary content and must stay accessible.
        if (component == ".git" || (first && component == ".ymh")) {
            return true;
        }
        first = false;
    }
    return false;
}

bool path_is_global_state(const std::filesystem::path& candidate) {
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0' || !candidate.is_absolute()) {
        return false;
    }
    const std::filesystem::path target = candidate.lexically_normal();
    const auto is_under = [&target](const std::filesystem::path& root) {
        const std::filesystem::path normalized = root.lexically_normal();
        if (target == normalized) {
            return true;
        }
        const std::filesystem::path relative = target.lexically_relative(normalized);
        return !relative.empty() && !relative.is_absolute() &&
               relative.begin()->string() != "..";
    };
    if (is_under(std::filesystem::path{home} / ".ymh")) {
        return true;
    }
    if (const char* override = std::getenv("YMH_RUNTIME_DIR");
        override != nullptr && *override != '\0' && is_under(override)) {
        return true;
    }
    const char* temporary = std::getenv("TMPDIR");
    const std::filesystem::path runtime_base =
        (temporary != nullptr && *temporary != '\0') ? std::filesystem::path{temporary}
                                                     : std::filesystem::path{"/tmp"};
    return is_under(runtime_base /
                    ("ymh-" + std::to_string(static_cast<long long>(::geteuid()))));
}

bool path_is_readable_git_metadata(const std::filesystem::path& canonical_root,
                                   const std::filesystem::path& candidate) {
    const std::filesystem::path root = canonical_root.lexically_normal();
    const std::filesystem::path target = candidate.lexically_normal();
    if (!root.is_absolute() || !target.is_absolute()) {
        return false;
    }
    const std::filesystem::path relative = target.lexically_relative(root);
    if (relative.empty() || relative.is_absolute()) {
        return false;
    }
    bool                     inside_git = false;
    std::vector<std::string> tail;
    for (const std::filesystem::path& component : relative) {
        const std::string name = component.string();
        if (name.empty() || name == ".") {
            continue;
        }
        if (name == "..") {
            return false;
        }
        if (!inside_git) {
            if (name == ".git") {
                inside_git = true;
            }
            continue;
        }
        tail.push_back(name);
    }
    return inside_git && readable_git_tail(tail);
}

} // namespace ymh
