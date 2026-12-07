#pragma once

// Spec 90 (90-D13/H1/N3): lexical component-wise protection. True iff any
// root-relative component is exactly ".git" at any depth, or ".ymh" as the
// first root-relative component. The workspace's own metadata stays protected;
// a nested project's `.ymh` is ordinary project content. Case-sensitive, no
// I/O, no symlink resolution. Used by both policy (evaluate/remember) and
// execution (LocalFilesystem::grep/glob, tool canonical checks) -- one shared
// implementation (LOW-6).

#include <filesystem>

namespace ymh {

// 90-D24 (Rev 9; simplified Rev 12): canonical /tmp only. Cached
// weakly_canonical("/tmp"); empty when /tmp is unavailable. No $TMPDIR, no
// $XDG_RUNTIME_DIR, no per-user base.
[[nodiscard]] const std::filesystem::path& canonical_tmp_root();

// 90-D23/PS28: lexical, component-wise, absolute, strict. Rejects an empty
// canonical root, a relative candidate, and any ".." component before
// normalization. `/tmp` itself is not under: equality is false.
[[nodiscard]] bool path_is_under_tmp_root(
    const std::filesystem::path& canonical_tmp_root,
    const std::filesystem::path& candidate);

[[nodiscard]] bool path_is_protected(
    const std::filesystem::path& canonical_root,
    const std::filesystem::path& candidate);

// User-global ymh state (`~/.ymh`). It is outside every project root, so the
// root-relative protection above cannot see it; tools and shell must treat it
// as protected explicitly (session history, project metadata, user skills).
[[nodiscard]] bool path_is_global_state(const std::filesystem::path& candidate);

// 113-D2 extended to the file tools: a concrete file below a `.git` directory
// that is routine read-only metadata (HEAD-like files, refs/**, logs/**,
// rebase-merge/**, rebase-apply/**, sequencer/**, info/**, packed-refs, index,
// and commit-message files). Config, hooks, credentials, object/module storage,
// and every write stay protected. Lexical, like `path_is_protected`; callers
// that need symlink safety canonicalize first.
[[nodiscard]] bool path_is_readable_git_metadata(
    const std::filesystem::path& canonical_root,
    const std::filesystem::path& candidate);

} // namespace ymh
