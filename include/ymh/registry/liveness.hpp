#pragma once

// Host liveness primitives for the workspace registry (03 §6.3, R5, R6).
//
// Local liveness is process/socket-primary: a daemon is live HERE only when a
// process in this PID namespace owns the advertised AF_UNIX socket. The daemon
// also holds `<workspace>/.ymh/daemon.<host>.lock` for its whole lifetime;
// because a shared/NFS flock is visible from every host, a held lock without a
// local socket owner means the daemon is on another machine (`Remote`), not
// here. The host qualifier keeps one daemon per host per workspace.
// The kernel releases the lock on process death, including SIGKILL (§9.7).

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace ymh {

// Best-effort diagnostic read from a held sidecar lock. The contents are
// self-reported and non-authoritative (02 §5.1); only `held` comes from the
// kernel flock. `pid`/`bootId` are populated when the diagnostic parses.
struct WorkspaceLockProbe {
    bool                        held = false;
    std::optional<std::int32_t> pid;
    std::optional<std::string>  bootId;
    std::optional<std::string>  build;         // daemon YMH_VERSION, when written
    std::optional<std::string>  configDigest;  // daemon config fingerprint
};

// `open(<workspace>/.ymh/daemon.<host>.lock, O_RDWR|O_CREAT|O_CLOEXEC, 0600)`,
// then `flock(LOCK_EX|LOCK_NB)`: success ⇒ the lock is free (`held = false`),
// `EWOULDBLOCK` ⇒ held (read the diagnostic). A missing/unopenable lock file is
// reported as not held; callers treat that as "no live daemon".
[[nodiscard]] WorkspaceLockProbe probeWorkspaceLock(
    const std::filesystem::path& workspaceRoot);

// 88-A3 (spec 88 §7): the create-controlling overload. With
// `create_if_missing == false` the probe opens the existing lock file
// `O_RDONLY|O_CLOEXEC` and never creates `<ws>/.ymh/daemon.<host>.lock`, so
// `ymh doctor` stays read-only (DOC1/88-D5); a missing file reports not held.
// The read-only path takes `LOCK_SH|LOCK_NB` instead of `LOCK_EX`: an exclusive
// writer lock on an O_RDONLY descriptor fails on NFS, which used to look like a
// free lock. A shared lock still fails when the daemon holds the exclusive one.
// The 1-arg overload above delegates here with `create_if_missing == true` and is
// behaviourally unchanged for all existing callers. Caller: `run_doctor`
// (create_if_missing == false); every existing caller keeps the 1-arg overload.
[[nodiscard]] WorkspaceLockProbe probeWorkspaceLock(
    const std::filesystem::path& workspaceRoot, bool create_if_missing);

// `kill(pid, 0)` classification (§6.3 rule 3). Only `ESRCH` proves death;
// `EPERM` means "exists but not ours" ⇒ Alive.
enum class KillHint : std::uint8_t { Alive, Dead, Unknown };

[[nodiscard]] KillHint killHint(std::int32_t pid);

} // namespace ymh
