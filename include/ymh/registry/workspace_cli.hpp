#pragma once

// `ymh workspace` command surface (03 §7.2): `ymh workspace add <path>` and
// `ymh workspace list`. Kept in the registry component so the CLI layer only
// forwards argv; all registry knowledge stays here.

#include <cstddef>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include "ymh/registry/registry.hpp"

namespace ymh {

// One target resolver shared by `workspace stop|restart|remove` and `doctor`.
// Resolution order is exact ID, exact canonical path, exact display title, then
// an unambiguous prefix of any of those. A prefix matching more than one
// workspace is reported as ambiguous rather than guessed.
struct WorkspaceTargetResolution {
    std::optional<WorkspaceRecord> resolved;
    std::vector<WorkspaceRecord>   ambiguous;
};

[[nodiscard]] WorkspaceTargetResolution resolve_workspace_target(
    const WorkspaceRegistry& registry, const std::string& target);

// Executes a `ymh workspace` invocation. `args` excludes the leading
// `ymh workspace` words: `{"add", "<path>"}`, `{"list"}`, or `{}` for usage.
// Returns a process exit code; diagnostics go to `err`.
int run_workspace_command(const std::vector<std::string>& args,
                          std::ostream& out,
                          std::ostream& err);

// `ymh workspace log [<target>] [--lines N]`: print the tail of the
// workspace's daemon log (`<root>/.ymh/host.log`) through the trusted CLI.
// The shell guard keeps `<root>/.ymh` closed to commands; this is the
// sanctioned read path for crash/spin diagnosis. `<target>` may be a path, a
// workspace ID, a display title, or an unambiguous prefix (default: cwd).
// `lines == 0` prints the whole file. Exit 0 printed, 1 missing/unreadable,
// 2 usage/unknown/ambiguous target.
int run_workspace_log(const std::vector<std::string>& args,
                      std::size_t                    lines,
                      std::ostream&                  out,
                      std::ostream&                  err);

// 112-D1: `ymh workspace remove <target> [--yes]`. Deletes a *non-running*
// workspace's registry row after removing its session junction rows (mirrors
// the switcher's delete cascade, 51-I23); `<workspace>/.ymh/` — including
// `sessions.db` — is never deleted. A live daemon claim is refused.
// `<target>` may be a full workspace ID, a path, a display title, or any
// unambiguous prefix of one of those (even a single character); if a prefix
// matches more than one workspace the command lists the candidates on `err`
// and exits 2 without touching the registry.
// `args` is `{"remove", "<workspace-id|path|title-prefix>"}`; exit codes follow
// `stop` (2 usage/unknown/ambiguous target, 3 registry unavailable, 1 refused,
// 0 removed).
int run_workspace_remove(const std::vector<std::string>& args,
                         bool assume_yes,
                         std::ostream& out,
                         std::ostream& err);

} // namespace ymh
