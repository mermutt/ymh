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
    // Stable key for the host that owns this project instance. A shared/NFS
    // home can be open from several servers; each gets its own project UUID and
    // session store. Empty marks a pre-host-key record that the first host may
    // claim.
    std::string                host;
    std::int64_t               createdAt = 0;
    std::int64_t               updatedAt = 0;
};

// A stable, filesystem-safe key for this machine (16 hex chars). Derived from
// `/etc/machine-id` plus the hostname; `YMH_HOST_KEY` overrides it (tests and
// unusual hosts). Two servers sharing an NFS home must not share this key.
[[nodiscard]] std::string host_key();

// Per-host daemon sidecar, log, and watch state. The sidecar lock is what makes
// two servers sharing a workspace independent; the log and watches are
// host-scoped for the same reason. Paths are not created here.
[[nodiscard]] std::filesystem::path workspace_lock_path(
    const std::filesystem::path& root);
[[nodiscard]] std::filesystem::path workspace_log_path(
    const std::filesystem::path& root);
[[nodiscard]] std::filesystem::path workspace_watch_state_path(
    const std::filesystem::path& root);

// `$HOME/.ymh`; throws when HOME is unset. The root is created 0700 on demand.
[[nodiscard]] std::filesystem::path global_project_root();
[[nodiscard]] std::filesystem::path projects_root();
[[nodiscard]] std::filesystem::path project_dir(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_metadata_path(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_sessions_root(const ProjectId& id);
[[nodiscard]] std::filesystem::path project_store_lock_path(const ProjectId& id);
// Host-scoped pointer cache: `<root>/.ymh/project.<host_key>`. The legacy
// unqualified `<root>/.ymh/project` is read as a fallback so an existing
// project can be claimed by the first host that opens it.
[[nodiscard]] std::filesystem::path project_pointer_path(const std::filesystem::path& root);

[[nodiscard]] ProjectId make_project_id();

// Where a workspace's sessions actually live: the global project store when it
// has been created, otherwise the legacy `<workspace>/.ymh` store. Read-only
// callers (export, catalog, CLI show/replay) must use this instead of assuming
// the legacy location; the paths are not created here.
struct SessionStorePaths {
    std::filesystem::path db_path;          // legacy or global sessions.db
    std::filesystem::path sessions_dir;     // legacy or global sessions/
    std::filesystem::path lock_path;        // host-qualified daemon lock (or legacy)
    std::filesystem::path store_lock_path;  // global project store lock; empty for legacy
    bool                  global = false;
};

[[nodiscard]] SessionStorePaths locate_session_store(const std::filesystem::path& workspace);

// A stable runtime directory component derived from the canonical root. Never
// used as durable identity; it only names the per-daemon runtime directory.
[[nodiscard]] std::string runtime_key_for_root(const std::filesystem::path& root);

[[nodiscard]] std::optional<ProjectRecord> load_project(const ProjectId& id);
// Current host's project for `root` (a record with an empty host is not
// returned; `resolve_project` may claim it).
[[nodiscard]] std::optional<ProjectRecord> find_project_by_root(
    const std::filesystem::path& root);
// Current host's projects only. Other hosts' projects for the same shared root
// stay in the index but are not user-visible here.
[[nodiscard]] std::vector<ProjectRecord> list_projects();
bool update_project_title(const ProjectId& id, std::string_view title);

// Resolve the project for `root`:
//   1. this host's `<root>/.ymh/project.<host_key>` pointer, updating a moved
//      root; the legacy unqualified pointer is a fallback;
//   2. this host's canonical-root match in the global index;
//   3. a new UUID. A pre-host-key record with an empty host is claimed once.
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
