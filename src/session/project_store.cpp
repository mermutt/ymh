#include "ymh/session/project_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace ymh {
namespace {

using Json = nlohmann::json;

constexpr std::string_view kProjectSchema  = "ymh.project/1";
constexpr std::string_view kPointerSchema  = "ymh.project-pointer/1";
constexpr std::string_view kProjectsDir    = "projects";
constexpr std::string_view kSessionsDir    = "sessions";
constexpr std::string_view kStoreLockName  = "store.lock";

std::atomic<bool> g_registry_migration_running{false};
void              migrate_legacy_registry_once();

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void ensure_private_directory(const std::filesystem::path& directory) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        throw std::runtime_error("cannot create " + directory.string() + ": " +
                                 error.message());
    }
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    if (error) {
        throw std::runtime_error("cannot secure " + directory.string() + ": " +
                                 error.message());
    }
}

bool write_all(int fd, std::string_view body) {
    std::size_t written = 0;
    while (written < body.size()) {
        const ssize_t count = ::write(fd, body.data() + written, body.size() - written);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    return true;
}

void atomic_write(const std::filesystem::path& target, std::string_view body) {
    ensure_private_directory(target.parent_path());
    const std::filesystem::path temp =
        target.string() + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw std::runtime_error("cannot write " + target.string() + ": " +
                                 std::strerror(errno));
    }
    bool ok = write_all(fd, body);
    if (ok && ::fsync(fd) != 0) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)::unlink(temp.c_str());
        throw std::runtime_error("cannot write " + target.string());
    }
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        (void)::unlink(temp.c_str());
        throw std::runtime_error("cannot replace " + target.string() + ": " +
                                 std::strerror(errno));
    }
}

std::optional<Json> read_json(const std::filesystem::path& path) {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        return std::nullopt;
    }
    try {
        return Json::parse(input);
    } catch (const Json::exception&) {
        return std::nullopt;
    }
}

std::filesystem::path canonical_existing(const std::filesystem::path& root) {
    std::error_code error;
    const std::filesystem::path canonical = std::filesystem::canonical(root, error);
    if (error) {
        throw std::runtime_error("project root is not accessible: " + root.string() +
                                 ": " + error.message());
    }
    if (!std::filesystem::is_directory(canonical, error) || error) {
        throw std::runtime_error("project root is not a directory: " + canonical.string());
    }
    return canonical;
}

std::filesystem::path home_root() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
        throw std::runtime_error("HOME is not set; cannot locate the global ymh store");
    }
    std::error_code error;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(home, error);
    return error ? std::filesystem::path{home} : canonical;
}

void write_project_record(const ProjectRecord& project) {
    Json body{{"schema", std::string{kProjectSchema}},
              {"id", project.id.value},
              {"root", project.root.string()},
              {"title", project.title},
              {"created_at", project.createdAt},
              {"updated_at", project.updatedAt}};
    if (!project.host.empty()) {
        body["host"] = project.host;
    }
    atomic_write(project_metadata_path(project.id), body.dump(2) + "\n");
}

std::filesystem::path legacy_project_pointer_path(const std::filesystem::path& root) {
    return root / ".ymh" / "project";
}

void write_pointer(const std::filesystem::path& root, const ProjectId& id) {
    const Json body{{"schema", std::string{kPointerSchema}}, {"id", id.value}};
    atomic_write(project_pointer_path(root), body.dump(2) + "\n");
}

std::optional<ProjectId> read_pointer_file(const std::filesystem::path& path) {
    const std::optional<Json> document = read_json(path);
    if (!document.has_value() || !document->is_object()) {
        return std::nullopt;
    }
    if (document->value("schema", std::string{}) != kPointerSchema) {
        return std::nullopt;
    }
    const std::string id = document->value("id", std::string{});
    if (id.empty()) {
        return std::nullopt;
    }
    return ProjectId{id};
}

std::optional<ProjectId> read_pointer(const std::filesystem::path& root) {
    if (const std::optional<ProjectId> own = read_pointer_file(project_pointer_path(root));
        own.has_value()) {
        return own;
    }
    // Pre-host-key workspaces have one shared pointer. It is a fallback only:
    // `resolve_project` ignores a project already claimed by another host.
    return read_pointer_file(legacy_project_pointer_path(root));
}

class ScopedFd {
public:
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    ScopedFd(const ScopedFd&)            = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    [[nodiscard]] int get() const noexcept { return fd_; }

private:
    int fd_ = -1;
};

std::string hex_u64(std::uint64_t value) {
    constexpr char digits[] = "0123456789abcdef";
    std::array<char, 16> out{};
    for (int index = 15; index >= 0; --index) {
        out[static_cast<std::size_t>(index)] = digits[value & 0xF];
        value >>= 4;
    }
    return std::string{out.data(), out.size()};
}

} // namespace

std::filesystem::path global_project_root() {
    return home_root() / ".ymh";
}

std::filesystem::path projects_root() {
    return global_project_root() / std::string{kProjectsDir};
}

std::filesystem::path project_dir(const ProjectId& id) {
    return projects_root() / id.value;
}

std::filesystem::path project_metadata_path(const ProjectId& id) {
    return project_dir(id) / "project.json";
}

std::filesystem::path project_sessions_root(const ProjectId& id) {
    return project_dir(id) / std::string{kSessionsDir};
}

std::filesystem::path project_store_lock_path(const ProjectId& id) {
    return project_dir(id) / std::string{kStoreLockName};
}

std::filesystem::path project_pointer_path(const std::filesystem::path& root) {
    return root / ".ymh" / ("project." + host_key());
}

std::string host_key() {
    if (const char* override_value = std::getenv("YMH_HOST_KEY");
        override_value != nullptr && *override_value != '\0') {
        const std::string value = override_value;
        if (value != "." && value != ".." && value.find('/') == std::string::npos &&
            value.find('\\') == std::string::npos) {
            return value;
        }
    }

    static const std::string computed = [] {
        std::string seed;
        for (const char* candidate : {"/etc/machine-id", "/var/lib/dbus/machine-id"}) {
            std::ifstream input{candidate, std::ios::binary};
            if (!input) {
                continue;
            }
            std::string machine_id;
            std::getline(input, machine_id);
            while (!machine_id.empty() &&
                   (machine_id.back() == '\r' || machine_id.back() == '\n')) {
                machine_id.pop_back();
            }
            if (!machine_id.empty()) {
                seed = machine_id;
                break;
            }
        }
        char hostname[256]{};
        if (::gethostname(hostname, sizeof(hostname) - 1) == 0) {
            if (!seed.empty()) {
                seed.push_back('\n');
            }
            seed += hostname;
        }
        if (seed.empty()) {
            seed = "ymh-host";
        }
        std::uint64_t hash = 1469598103934665603ULL;
        for (const unsigned char byte : seed) {
            hash ^= byte;
            hash *= 1099511628211ULL;
        }
        return hex_u64(hash);
    }();
    return computed;
}

std::filesystem::path workspace_lock_path(const std::filesystem::path& root) {
    return root / ".ymh" / ("daemon." + host_key() + ".lock");
}

std::filesystem::path workspace_log_path(const std::filesystem::path& root) {
    return root / ".ymh" / ("host." + host_key() + ".log");
}

std::filesystem::path workspace_watch_state_path(const std::filesystem::path& root) {
    return root / ".ymh" / ("watches." + host_key() + ".json");
}

SessionStorePaths locate_session_store(const std::filesystem::path& workspace) {
    SessionStorePaths paths;
    paths.db_path      = workspace / ".ymh" / "sessions.db";
    paths.sessions_dir = workspace / ".ymh" / "sessions";
    paths.lock_path    = workspace / ".ymh" / "daemon.lock";

    std::optional<ProjectRecord> project;
    try {
        project = find_project_by_root(workspace);
    } catch (const std::exception&) {
        // A missing/broken global index falls back to the legacy store.
    }
    if (!project.has_value()) {
        return paths;
    }

    std::error_code error;
    const bool global =
        (std::filesystem::is_directory(project_sessions_root(project->id), error) && !error) ||
        (std::filesystem::is_regular_file(project_dir(project->id) / "sessions.db", error) &&
         !error);
    if (!global) {
        return paths;
    }

    paths.global          = true;
    paths.db_path         = project_dir(project->id) / "sessions.db";
    paths.sessions_dir    = project_sessions_root(project->id);
    paths.store_lock_path = project_store_lock_path(project->id);
    paths.lock_path       = workspace_lock_path(workspace);
    return paths;
}

ProjectId make_project_id() {
    std::array<unsigned char, 16> bytes{};
    std::random_device            device;
    for (auto& byte : bytes) {
        byte = static_cast<unsigned char>(device() & 0xFF);
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
    char text[37]{};
    std::snprintf(text, sizeof(text),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
                  "%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6],
                  bytes[7], bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13],
                  bytes[14], bytes[15]);
    return ProjectId{std::string{text}};
}

std::string runtime_key_for_root(const std::filesystem::path& root) {
    const std::string text = canonical_existing(root).generic_string();
    std::uint64_t     hash = 1469598103934665603ULL;
    for (const unsigned char byte : text) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hex_u64(hash);
}

std::optional<ProjectRecord> load_project(const ProjectId& id) {
    if (id.value.empty()) {
        return std::nullopt;
    }
    const std::optional<Json> document = read_json(project_metadata_path(id));
    if (!document.has_value() || !document->is_object()) {
        return std::nullopt;
    }
    if (document->value("schema", std::string{}) != kProjectSchema) {
        return std::nullopt;
    }
    if (document->value("id", std::string{}) != id.value) {
        return std::nullopt;
    }
    const std::string root = document->value("root", std::string{});
    if (root.empty()) {
        return std::nullopt;
    }
    ProjectRecord project;
    project.id        = id;
    project.root      = root;
    project.title     = document->value("title", std::string{});
    project.host      = document->value("host", std::string{});
    project.createdAt = document->value("created_at", std::int64_t{0});
    project.updatedAt = document->value("updated_at", std::int64_t{0});
    return project;
}

std::optional<ProjectRecord> find_project_by_root(const std::filesystem::path& root) {
    const std::filesystem::path canonical = canonical_existing(root);
    for (const ProjectRecord& project : list_projects()) {
        std::error_code error;
        const std::filesystem::path candidate =
            std::filesystem::weakly_canonical(project.root, error);
        if (!error && candidate == canonical) {
            return project;
        }
    }
    return std::nullopt;
}

bool update_project_title(const ProjectId& id, std::string_view title) {
    std::optional<ProjectRecord> project = load_project(id);
    if (!project.has_value()) {
        return false;
    }
    project->title     = std::string{title};
    project->updatedAt = now_ms();
    try {
        write_project_record(*project);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

namespace {
std::vector<ProjectRecord> list_all_projects() {
    std::vector<ProjectRecord> projects;
    std::error_code            error;
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator iterator{projects_root(), error};
         !error && iterator != end; iterator.increment(error)) {
        if (!iterator->is_directory(error) || error) {
            error.clear();
            continue;
        }
        const std::string id = iterator->path().filename().string();
        if (const std::optional<ProjectRecord> project = load_project(ProjectId{id});
            project.has_value()) {
            projects.push_back(*project);
        }
    }
    std::sort(projects.begin(), projects.end(),
              [](const ProjectRecord& left, const ProjectRecord& right) {
                  return left.root < right.root;
              });
    return projects;
}

std::optional<ProjectRecord> find_unclaimed_or_owned_project(
    const std::filesystem::path& canonical, const std::string& host) {
    std::optional<ProjectRecord> unclaimed;
    for (const ProjectRecord& project : list_all_projects()) {
        std::error_code error;
        const std::filesystem::path candidate =
            std::filesystem::weakly_canonical(project.root, error);
        if (error || candidate != canonical) {
            continue;
        }
        if (project.host == host) {
            return project;
        }
        if (project.host.empty() && !unclaimed.has_value()) {
            unclaimed = project;
        }
    }
    return unclaimed;
}
} // namespace

std::vector<ProjectRecord> list_projects() {
    migrate_legacy_registry_once();
    const std::string          host = host_key();
    std::vector<ProjectRecord> projects;
    for (ProjectRecord& project : list_all_projects()) {
        if (project.host == host) {
            projects.push_back(std::move(project));
        }
    }
    return projects;
}

ProjectRecord resolve_project(const std::filesystem::path& root, std::string_view title) {
    migrate_legacy_registry_once();
    const std::filesystem::path canonical = canonical_existing(root);
    const std::string           host      = host_key();
    // `$HOME` itself is a valid root: its `.ymh` directory is the global store,
    // and the workspace-local names (`project.<host>`, `watches.<host>.json`,
    // `skills/`, ...) do not collide with the global `projects/` tree. Roots
    // *inside* the global store remain refused below.
    const std::filesystem::path global_root = global_project_root();
    const std::string           global_text = global_root.generic_string();
    const std::string           root_text   = canonical.generic_string();
    if (root_text == global_text ||
        (root_text.size() > global_text.size() &&
         root_text.compare(0, global_text.size(), global_text) == 0 &&
         root_text[global_text.size()] == '/')) {
        throw std::runtime_error("the global ymh store cannot be a project root");
    }

    // Serialize project creation/index updates across daemons and CLI
    // processes so two first opens cannot mint different UUIDs for one root.
    ensure_private_directory(projects_root());
    ScopedFd index_lock(::open((projects_root() / ".index.lock").c_str(),
                               O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    if (index_lock.get() < 0 || ::flock(index_lock.get(), LOCK_EX) != 0) {
        throw std::runtime_error("cannot lock the global project index");
    }

    std::optional<ProjectRecord> project;
    if (const std::optional<ProjectId> pointer = read_pointer(canonical);
        pointer.has_value()) {
        project = load_project(*pointer);
        if (project.has_value() && project->host != host && !project->host.empty()) {
            // The shared legacy pointer names another host's project.
            project.reset();
        }
    }
    if (!project.has_value()) {
        project = find_unclaimed_or_owned_project(canonical, host);
    }
    if (project.has_value()) {
        bool dirty = false;
        if (project->root != canonical) {
            project->root      = canonical;
            project->updatedAt = now_ms();
            dirty              = true;
        }
        if (project->host.empty()) {
            // One-time claim of a pre-host-key record by the first host that
            // opens it. The index lock serializes concurrent claims.
            project->host      = host;
            project->updatedAt = now_ms();
            dirty              = true;
        }
        if (dirty) {
            write_project_record(*project);
        }
    }

    if (!project.has_value()) {
        ProjectRecord created;
        created.id        = make_project_id();
        created.root      = canonical;
        created.title     = title.empty() ? canonical.filename().string() : std::string{title};
        created.host      = host;
        created.createdAt = now_ms();
        created.updatedAt = created.createdAt;
        ensure_private_directory(project_dir(created.id));
        write_project_record(created);
        project = std::move(created);
    }

    write_pointer(canonical, project->id);
    return *project;
}

namespace {
void migrate_legacy_registry_once() {
    if (g_registry_migration_running.exchange(true)) {
        return;
    }
    struct Reset {
        ~Reset() { g_registry_migration_running.store(false); }
    } reset;

    try {
        const std::filesystem::path marker =
            global_project_root() / ".legacy-registry-migrated";
        std::error_code error;
        if (std::filesystem::exists(marker, error) && !error) {
            return;
        }

        std::filesystem::path state;
        if (const char* xdg = std::getenv("XDG_STATE_HOME");
            xdg != nullptr && *xdg != '\0') {
            state = std::filesystem::path{xdg} / "ymh";
        } else {
            state = home_root() / ".local" / "state" / "ymh";
        }
        const std::filesystem::path database = state / "registry.db";
        if (!std::filesystem::is_regular_file(database, error) || error) {
            ensure_private_directory(global_project_root());
            atomic_write(marker, "no-legacy-registry\n");
            return;
        }

        sqlite3* db = nullptr;
        if (sqlite3_open_v2(database.c_str(), &db,
                            SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr) !=
            SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close_v2(db);
            }
            return;
        }
        struct Closer {
            sqlite3* db;
            ~Closer() { sqlite3_close_v2(db); }
        } closer{db};

        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(db,
                               "SELECT canonical_path, display_title FROM workspaces",
                               -1, &statement, nullptr) != SQLITE_OK) {
            return;
        }
        std::vector<std::pair<std::string, std::string>> rows;
        while (sqlite3_step(statement) == SQLITE_ROW) {
            const unsigned char* path = sqlite3_column_text(statement, 0);
            const unsigned char* title = sqlite3_column_text(statement, 1);
            if (path != nullptr) {
                rows.emplace_back(reinterpret_cast<const char*>(path),
                                  title == nullptr
                                      ? std::string{}
                                      : std::string{reinterpret_cast<const char*>(title)});
            }
        }
        sqlite3_finalize(statement);

        for (const auto& [path, title] : rows) {
            std::error_code path_error;
            if (std::filesystem::is_directory(path, path_error) && !path_error) {
                try {
                    (void)resolve_project(path, title);
                } catch (const std::exception&) {
                }
            }
        }
        ensure_private_directory(global_project_root());
        atomic_write(marker, "migrated\n");
    } catch (const std::exception&) {
    }
}
} // namespace

bool migrate_legacy_project_store(const ProjectRecord& project) {
    const std::filesystem::path legacy_dir = project.root / ".ymh" / "sessions";
    const std::filesystem::path legacy_db  = project.root / ".ymh" / "sessions.db";
    std::error_code             error;
    const bool                  has_legacy_dir =
        std::filesystem::is_directory(legacy_dir, error) && !error;
    const bool has_legacy_db =
        std::filesystem::is_regular_file(legacy_db, error) && !error;
    const auto has_legacy_tree = [&](std::string_view name) {
        std::error_code tree_error;
        return std::filesystem::is_directory(project.root / ".ymh" / std::string{name},
                                             tree_error) &&
               !tree_error;
    };
    if (!has_legacy_dir && !has_legacy_db && !has_legacy_tree("checkpoints") &&
        !has_legacy_tree("transcripts")) {
        return true;
    }

    const std::filesystem::path global_sessions = project_sessions_root(project.id);
    const bool                  has_global_sessions =
        std::filesystem::is_directory(global_sessions, error) && !error;

    const int lock_fd =
        ::open(workspace_lock_path(project.root).c_str(),
               O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        return false;
    }
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(lock_fd);
        return false;
    }

    bool ok = true;
    try {
        ensure_private_directory(project_dir(project.id));
        if (has_legacy_dir && !has_global_sessions) {
            const std::filesystem::path staging =
                project_dir(project.id) / ("sessions.migrating." + std::to_string(::getpid()));
            std::filesystem::remove_all(staging, error);
            error.clear();
            std::filesystem::copy(legacy_dir, staging,
                                  std::filesystem::copy_options::recursive |
                                      std::filesystem::copy_options::copy_symlinks,
                                  error);
            if (error) {
                ok = false;
            } else {
                std::filesystem::rename(staging, global_sessions, error);
                if (error) {
                    ok = false;
                } else {
                    std::filesystem::remove_all(legacy_dir, error);
                }
            }
            if (!ok) {
                std::filesystem::remove_all(staging, error);
            }
        }
        const std::filesystem::path global_db = project_dir(project.id) / "sessions.db";
        if (ok && has_legacy_db && !std::filesystem::exists(global_db, error)) {
            std::filesystem::copy_file(legacy_db, global_db,
                                       std::filesystem::copy_options::none, error);
            if (error) {
                ok = false;
            }
        }
        const auto move_legacy_tree = [&](std::string_view name) {
            const std::filesystem::path legacy = project.root / ".ymh" / std::string{name};
            const std::filesystem::path global = project_dir(project.id) / std::string{name};
            std::error_code             tree_error;
            if (!std::filesystem::is_directory(legacy, tree_error) || tree_error ||
                std::filesystem::exists(global, tree_error)) {
                return;
            }
            std::filesystem::copy(legacy, global,
                                  std::filesystem::copy_options::recursive |
                                      std::filesystem::copy_options::copy_symlinks,
                                  tree_error);
            if (tree_error) {
                ok = false;
                return;
            }
            std::filesystem::remove_all(legacy, tree_error);
        };
        if (ok) {
            move_legacy_tree("checkpoints");
            move_legacy_tree("transcripts");
        }
    } catch (...) {
        ok = false;
    }

    (void)::flock(lock_fd, LOCK_UN);
    ::close(lock_fd);
    return ok;
}

} // namespace ymh
