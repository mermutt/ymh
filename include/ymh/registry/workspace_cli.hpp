#pragma once

// `ymh daemon` read commands (list/log) kept in the registry component so
// the CLI layer only forwards argv; daemon stop remains in cli.cpp.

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

// Executes a `ymh daemon` read invocation. `args` excludes the leading
// `ymh daemon` words: `{"list"}`, `{"log", ...}`, or `{}` for usage.
// Returns a process exit code; diagnostics go to `err`.
int run_workspace_command(const std::vector<std::string>& args,
                          std::ostream& out,
                          std::ostream& err);

// `ymh daemon log [<target>] [--lines N]`: print the tail of the
// workspace's daemon log (`<root>/.ymh/host.<host>.log`, with a legacy
// `host.log` fallback) through the trusted CLI.
// The shell guard keeps `<root>/.ymh` closed to commands; this is the
// sanctioned read path for crash/spin diagnosis. `<target>` may be a path, a
// workspace ID, a display title, or an unambiguous prefix (default: cwd).
// `lines == 0` prints the whole file. Exit 0 printed, 1 missing/unreadable,
// 2 usage/unknown/ambiguous target.
int run_workspace_log(const std::vector<std::string>& args,
                      std::size_t                    lines,
                      std::ostream&                  out,
                      std::ostream&                  err);



} // namespace ymh
