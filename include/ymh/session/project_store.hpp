#pragma once

// User-global project/session index, Claude-Code-style.
//
// A project is not a lifecycle object. It is a durable UUID plus a canonical
// root and title. `<root>/.ymh/project` is a pointer cache so a moved project
// can recover its history; if the pointer is absent, the canonical root match
// in `~/.ymh/projects/*/project.json` is authoritative.
//
// Sessions live under `~/.ymh/projects/<id>/sessions/`. Project policy
// (permissions, watches, skills, handoffs) stays under `<root>/.ymh/`.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ymh {

struct ProjectId {
    std::string value;

    auto operator<=>(const ProjectId&) const = default;
};

struct ProjectRecord {
    ProjectId                  id;
    std::filesystem::path      root;
    std::string                title;
    std::int64_t               createdAt = 0;
    std::int64_t               updatedAt = 0;
};

// `$HOME/.ymh`; throws when HOME is unset. The root is created 0700 on demand.
[[nodiscard]] std::filesystem::path global_project_root();
[[nodiscard]] std::filesystem::path projects_root();
[[nodiscard]] std::filesystem::path project_dir(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_metadata_path(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_sessions_root(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_store_lock_path(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_pointer_path(const std::filesystem::path& root);

[[nodiscard]] ProjectId make_project_id();

// Where a workspace's sessions actually live: the global project store when it
// has been created, otherwise the legacy `<workspace>/.ymh` store. Read-only
// callers (export, catalog, CLI show/replay) must use this instead of assuming
// the legacy location; the paths are not created here.
struct SessionStorePaths {
    std::filesystem::path db_path;          // legacy or global sessions.db
    std::filesystem::path sessions_dir;     // legacy or global sessions/
    std::filesystem::path lock_path;        // <workspace>/.ymh/daemon.lock
    std::filesystem::path store_lock_path;  // global project store lock; empty for legacy
    bool                  global = false;
};

[[nodiscard]] SessionStorePaths locate_session_store(const std::filesystem::path& workspace);

// A stable runtime directory component derived from the canonical root. Never
// used as durable identity; it only names the per-daemon runtime directory.
[[nodiscard]] std::string runtime_key_for_root(const std::filesystem::path& root);

[[nodiscard]] std::optional<ProjectRecord> load_project(const ProjectId& id);
[[nodiscard]] std::optional<ProjectRecord> find_project_by_root(
    const std::filesystem::path& root);
[[nodiscard]] std::vector<ProjectRecord> list_projects();
bool update_project_title(const ProjectId& id, std::string_view title);

// Resolve the project for `root`:
//   1. `<root>/.ymh/project` pointer, updating a moved root;
//   2. canonical-root match in the global index;
//   3. a new UUID.
// Creates `~/.ymh/projects/<id>` and the pointer. `$HOME` is allowed (its
// `.ymh` is the global store); roots inside the global store are refused.
[[nodiscard]] ProjectRecord resolve_project(const std::filesystem::path& root,
                                            std::string_view               title);

// One-time move of `<root>/.ymh/sessions/` (and a legacy `sessions.db`) into
// the global project store. Requires the project daemon lock; returns false
// when another process holds it. Idempotent: a present global `sessions/`
// wins. Daemon startup calls this before opening the store.
bool migrate_legacy_project_store(const ProjectRecord& project);

} // namespace ymh
