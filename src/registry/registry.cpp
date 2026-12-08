#include "ymh/registry/registry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "ymh/host/runtime_paths.hpp"
#include "ymh/registry/liveness.hpp"
#include "ymh/registry/process_scan.hpp"
#include "ymh/session/project_store.hpp"
#include "ymh/session/session_persistence.hpp"

namespace ymh {
namespace {

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::vector<ProjectRecord> projects_or_empty() {
    try {
        return list_projects();
    } catch (const std::exception&) {
        return {};
    }
}

std::optional<ProjectRecord> project_by_id(const WorkspaceId& id) {
    return load_project(ProjectId{id.value});
}

std::optional<ProjectRecord> project_by_root(const std::filesystem::path& root) {
    try {
        return find_project_by_root(root);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::filesystem::path socket_for(const ProjectId& id) {
    try {
        return host_socket_path(id.value);
    } catch (const std::exception&) {
        return {};
    }
}

std::optional<WorkspaceRecord> make_record(const ProjectRecord& project) {
    WorkspaceRecord record;
    record.id            = WorkspaceId{project.id.value};
    record.canonicalPath = project.root;
    record.displayTitle  = project.title;
    record.createdAt     = project.createdAt;
    record.updatedAt     = project.updatedAt;
    try {
        const WorkspaceLockProbe lock = probeWorkspaceLock(project.root, false);
        if (lock.held) {
            HostClaim claim;
            claim.workspace  = record.id;
            claim.pid        = lock.pid.value_or(0);
            claim.socketPath = socket_for(project.id);
            if (lock.bootId.has_value()) {
                claim.bootId = HostBootId{*lock.bootId};
            }
            record.host        = claim;
            record.heartbeatAt = now_ms();
        }
    } catch (const std::exception&) {
    }
    return record;
}

PersistenceConfig store_config(const ProjectRecord& project) {
    PersistenceConfig config;
    config.workspace_root = project.root;
    config.db_path        = project_dir(project.id) / "sessions.db";
    config.lock_path      = project.root / ".ymh" / "daemon.lock";
    config.store_lock_path = project_store_lock_path(project.id);
    config.boot_id        = BootId{"registry-read"};
    return config;
}

} // namespace

std::filesystem::path default_state_dir() {
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg != nullptr && *xdg != '\0') {
        return std::filesystem::path{xdg} / "ymh";
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
        return std::filesystem::temp_directory_path() / "ymh-state";
    }
    return std::filesystem::path{home} / ".local" / "state" / "ymh";
}

std::filesystem::path default_registry_db_path() { return default_state_dir() / "registry.db"; }
std::filesystem::path default_registry_lock_path() {
    return default_state_dir() / "registry.lock";
}

void ensure_state_dir(const std::filesystem::path& dir) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        throw RegistryError(RegistryErrorCode::OpenFailed,
                            "cannot create state directory: " + error.message());
    }
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
}

RegistryConfig default_registry_config() {
    RegistryConfig config;
    config.db_path   = default_registry_db_path();
    config.lock_path = default_registry_lock_path();
    return config;
}

std::string generate_uuid_v4() {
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
    return std::string{text};
}

struct WorkspaceRegistry::Impl {
    RegistryConfig config;
    bool           writable = false;
};

WorkspaceRegistry::WorkspaceRegistry(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WorkspaceRegistry::~WorkspaceRegistry() = default;

std::unique_ptr<WorkspaceRegistry> WorkspaceRegistry::open(const RegistryConfig& config) {
    auto impl    = std::make_unique<Impl>();
    impl->config = config;
    impl->writable = true;
    return std::unique_ptr<WorkspaceRegistry>(new WorkspaceRegistry(std::move(impl)));
}

std::unique_ptr<WorkspaceRegistry> WorkspaceRegistry::openReadOnly(const RegistryConfig& config) {
    auto impl      = std::make_unique<Impl>();
    impl->config   = config;
    impl->writable = false;
    return std::unique_ptr<WorkspaceRegistry>(new WorkspaceRegistry(std::move(impl)));
}

bool WorkspaceRegistry::isInitialized() const { return true; }

std::vector<WorkspaceRecord> WorkspaceRegistry::listWorkspaces() const {
    std::vector<WorkspaceRecord> records;
    for (const ProjectRecord& project : projects_or_empty()) {
        if (std::optional<WorkspaceRecord> record = make_record(project);
            record.has_value()) {
            records.push_back(std::move(*record));
        }
    }
    std::sort(records.begin(), records.end(),
              [](const WorkspaceRecord& left, const WorkspaceRecord& right) {
                  return left.canonicalPath < right.canonicalPath;
              });
    return records;
}

std::optional<WorkspaceRecord> WorkspaceRegistry::findById(WorkspaceId id) const {
    const std::optional<ProjectRecord> project = project_by_id(id);
    if (!project.has_value()) {
        return std::nullopt;
    }
    return make_record(*project);
}

std::optional<WorkspaceRecord> WorkspaceRegistry::findByCanonicalPath(
    const std::filesystem::path& path) const {
    const std::optional<ProjectRecord> project = project_by_root(path);
    if (!project.has_value()) {
        return std::nullopt;
    }
    return make_record(*project);
}

std::vector<WorkspaceSessionRecord> WorkspaceRegistry::listSessions(WorkspaceId workspace) const {
    std::vector<WorkspaceSessionRecord> records;
    const std::optional<ProjectRecord> project = project_by_id(workspace);
    if (!project.has_value()) {
        return records;
    }
    try {
        const auto store = SessionPersistence::openReadOnly(store_config(*project));
        std::vector<SessionHeader> headers = store->list();
        std::sort(headers.begin(), headers.end(),
                  [](const SessionHeader& left, const SessionHeader& right) {
                      if (left.createdAt != right.createdAt) {
                          return left.createdAt < right.createdAt;
                      }
                      return left.id.value < right.id.value;
                  });
        records.reserve(headers.size());
        std::int64_t ordinal = 1;
        for (const SessionHeader& header : headers) {
            WorkspaceSessionRecord record;
            record.workspace = workspace;
            record.sessionId = header.id;
            record.ordinal   = ordinal++;
            record.createdAt = header.createdAt;
            records.push_back(record);
        }
    } catch (const std::exception&) {
    }
    return records;
}

std::optional<WorkspaceSessionRecord> WorkspaceRegistry::findSession(
    WorkspaceId workspace, SessionId session) const {
    for (const WorkspaceSessionRecord& record : listSessions(workspace)) {
        if (record.sessionId == session) {
            return record;
        }
    }
    return std::nullopt;
}

std::vector<SessionOrderEntry> WorkspaceRegistry::listSessionsOrdered(
    WorkspaceId workspace, const std::vector<SessionRef>& storeSessions) const {
    std::vector<SessionRef> sorted = storeSessions;
    std::sort(sorted.begin(), sorted.end(), [](const SessionRef& left, const SessionRef& right) {
        if (left.createdAt != right.createdAt) {
            return left.createdAt < right.createdAt;
        }
        return left.sessionId.value < right.sessionId.value;
    });
    std::vector<SessionOrderEntry> entries;
    entries.reserve(sorted.size());
    std::int64_t ordinal = 1;
    for (const SessionRef& ref : sorted) {
        entries.push_back(SessionOrderEntry{ref.sessionId, ordinal++, false, true});
    }
    (void)workspace;
    return entries;
}

std::optional<PendingMutation> WorkspaceRegistry::pendingMutation(WorkspaceId) const {
    return std::nullopt;
}

std::size_t WorkspaceRegistry::liveHostCount() const {
    std::size_t count = 0;
    for (const ProjectRecord& project : projects_or_empty()) {
        if (probeLiveness(WorkspaceId{project.id.value}) == HostLiveness::Live) {
            ++count;
        }
    }
    return count;
}

HostLiveness WorkspaceRegistry::probeLiveness(WorkspaceId workspace) const {
    const std::optional<ProjectRecord> project = project_by_id(workspace);
    if (!project.has_value()) {
        return HostLiveness::Absent;
    }
    std::error_code error;
    const std::filesystem::path socket = socket_for(project->id);
    if (!socket.empty() && socketOwnerPid(socket).has_value()) {
        return HostLiveness::Live;
    }
    const WorkspaceLockProbe lock = probeWorkspaceLock(project->root, false);
    if (lock.held) {
        return HostLiveness::Remote;
    }
    if (!socket.empty() && std::filesystem::exists(socket, error) && !error) {
        return HostLiveness::Stale;
    }
    return HostLiveness::Absent;
}

std::vector<SupervisorRow> WorkspaceRegistry::listSupervisors() const { return {}; }

std::size_t WorkspaceRegistry::freshSupervisorCount(
    std::int64_t, std::chrono::milliseconds,
    const std::optional<SupervisorId>&) const {
    return 0;
}

bool WorkspaceRegistry::hasFreshSupervisor(std::int64_t, std::chrono::milliseconds) const {
    return false;
}

WorkspaceRecord WorkspaceRegistry::registerWorkspace(
    const std::filesystem::path& canonicalPath, std::string displayTitle,
    std::optional<std::string>) {
    const ProjectRecord project = resolve_project(canonicalPath, displayTitle);
    if (!displayTitle.empty()) {
        (void)update_project_title(project.id, displayTitle);
    }
    const std::optional<WorkspaceRecord> record = make_record(project);
    if (!record.has_value()) {
        throw RegistryError(RegistryErrorCode::OpenFailed,
                            "cannot model project: " + canonicalPath.string());
    }
    return *record;
}

void WorkspaceRegistry::removeWorkspace(WorkspaceId id) {
    // There is no manageable workspace row. Project history/policy is deleted
    // explicitly with the filesystem, never through a lifecycle command.
    (void)id;
    throw RegistryError(RegistryErrorCode::WorkspaceNotEmpty,
                        "project data is removed with rm -rf");
}

void WorkspaceRegistry::setDisplayTitle(WorkspaceId id, std::string title) {
    (void)update_project_title(ProjectId{id.value}, title);
}

void WorkspaceRegistry::claimHost(HostClaim) {}
void WorkspaceRegistry::heartbeat(HostClaim) {}
void WorkspaceRegistry::releaseHost(WorkspaceId, HostBootId) {}

void WorkspaceRegistry::registerSupervisor(const SupervisorRow&) {}
bool WorkspaceRegistry::heartbeatSupervisor(const SupervisorId&, std::int64_t) { return true; }
bool WorkspaceRegistry::deregisterSupervisor(const SupervisorId&) { return true; }

std::size_t WorkspaceRegistry::pruneStaleSupervisors(std::int64_t,
                                                     std::chrono::milliseconds) {
    return 0;
}

bool WorkspaceRegistry::reapHost(WorkspaceId id) {
    const std::optional<ProjectRecord> project = project_by_id(id);
    if (!project.has_value()) {
        return false;
    }
    const WorkspaceLockProbe lock = probeWorkspaceLock(project->root, false);
    if (lock.held) {
        return false;
    }
    const std::filesystem::path socket = socket_for(project->id);
    if (socket.empty()) {
        return false;
    }
    std::error_code error;
    const bool removed = std::filesystem::remove(socket, error);
    return removed && !error;
}

WorkspaceSessionRecord WorkspaceRegistry::addSession(WorkspaceId workspace, SessionId session) {
    WorkspaceSessionRecord record;
    record.workspace = workspace;
    record.sessionId = session;
    record.createdAt = now_ms();
    return record;
}

void WorkspaceRegistry::removeSession(WorkspaceId, SessionId) {}
void WorkspaceRegistry::archiveSession(WorkspaceId, SessionId, bool) {}
void WorkspaceRegistry::reorderSession(WorkspaceId, SessionId, std::int64_t) {}

bool WorkspaceRegistry::holdsWriteLock() const { return impl_->writable; }
void WorkspaceRegistry::resolvePendingMutations() {}
void WorkspaceRegistry::bootstrap() {}
std::size_t WorkspaceRegistry::importSessionsFromDisk(WorkspaceId, const std::filesystem::path&) {
    return 0;
}
std::optional<std::string> WorkspaceRegistry::metaValue(std::string_view) const {
    return std::nullopt;
}

std::vector<SessionOrderEntry> orderSessions(
    const std::vector<WorkspaceSessionRecord>& junction,
    const std::vector<SessionRef>&             storeSessions) {
    std::vector<WorkspaceSessionRecord> ordered = junction;
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right) {
        return left.ordinal < right.ordinal;
    });
    std::vector<SessionOrderEntry> result;
    result.reserve(ordered.size() + storeSessions.size());
    std::vector<std::string> seen;
    for (const WorkspaceSessionRecord& record : ordered) {
        result.push_back(SessionOrderEntry{record.sessionId, record.ordinal, record.archived, true});
        seen.push_back(record.sessionId.value);
    }
    std::vector<SessionRef> remaining;
    for (const SessionRef& ref : storeSessions) {
        if (std::find(seen.begin(), seen.end(), ref.sessionId.value) == seen.end()) {
            remaining.push_back(ref);
        }
    }
    std::sort(remaining.begin(), remaining.end(), [](const auto& left, const auto& right) {
        if (left.createdAt != right.createdAt) {
            return left.createdAt < right.createdAt;
        }
        return left.sessionId.value < right.sessionId.value;
    });
    for (const SessionRef& ref : remaining) {
        result.push_back(SessionOrderEntry{ref.sessionId, 0, false, false});
    }
    return result;
}

} // namespace ymh
