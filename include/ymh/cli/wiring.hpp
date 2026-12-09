#pragma once

// Adapters from the layered `Config` (§37) onto the component config structs:
// `LLMProviderConfig` (08 §5.1), `PermissionConfig` (09), and `AgentConfig`
// (06 §3). Keeping these conversions out of `ymh_config` keeps that library
// free of a dependency on the agent/policy layers.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "ymh/agent/agent.hpp"
#include "ymh/agent/compactor.hpp"
#include "ymh/agent/handoff.hpp"
#include "ymh/config/config.hpp"
#include "ymh/llm/provider_registry.hpp"
#include "ymh/mcp/mcp_types.hpp"
#include "ymh/policy/permission_policy.hpp"
#include "ymh/registry/registry.hpp"
#include "ymh/session/session_persistence.hpp"
#include "ymh/skills/skill_catalog.hpp"
#include "ymh/transport/protocol.hpp"

namespace ymh {

[[nodiscard]] LLMProviderConfig to_provider_config(const Config& config);

// 54-D5: one config from an endpoint's resolved connection plus the selected
// model's profile. `model` is deliberately NOT copied (dispatch-inert, 54-D1(c));
// the per-request `LLMRequest.model` is authoritative.
[[nodiscard]] LLMProviderConfig to_provider_config(const ResolvedEndpoint& endpoint,
                                                   const ModelProfile&     profile);

[[nodiscard]] PermissionConfig to_permission_config(const Config& config);

// 15 §4.1/§5.6: map the layered `[mcp]` section onto the adapter config.
[[nodiscard]] McpConfig to_mcp_config(const Config& config);

// 20 §5.6: map the layered `[skills]` section onto the catalog config.
[[nodiscard]] SkillCatalogConfig to_skill_catalog_config(const Config& config);

// `system_prompt` defaults to `default_system_prompt()` when the config's
// `agent.system_prompt` is empty.
[[nodiscard]] AgentConfig to_agent_config(const Config& config);

// 13-context-compaction.md §3.2/§6.6: the compaction policy from the layered
// config. Validates `max_summary_bytes` against `PersistenceConfig::
// max_payload_bytes` (throws `ConfigError`, C18).
[[nodiscard]] CompactionPolicy to_compaction_policy(const Config& config);

// 82-D10: map the layered `[handoff]` section onto `HandoffPolicy`.
[[nodiscard]] HandoffPolicy to_handoff_policy(const Config& config);

[[nodiscard]] std::string default_system_prompt();

// 25-D3: the built-in plan-mode guidance section, used when
// `agent.plan.section` is empty.
[[nodiscard]] std::string default_plan_section();

// 89-D16 (L6): refuse a workspace whose canonical root is a strict ancestor of
// `home` (for example `/home`) or a sensitive system path (`/`, `/home`, `/etc`,
// `/usr`, ...). `$HOME` itself is allowed; its `.ymh` directory is the global
// project store, and the user chose that root explicitly. A non-nullopt result
// is the refusal detail; the daemon/CLI startup path prints it and exits 2
// before any turn runs. An empty `home` skips the home check.
[[nodiscard]] std::optional<std::string> clamp_or_refuse_root(
    const std::filesystem::path& canonical_root,
    const std::filesystem::path& home);

// Resolve the `/new [dir]` target for the TUI. Empty (or ".") returns
// `active_root`. `~` and `~/...` expand against `home`; a relative path
// resolves against `active_root`. The result is canonical, must be an existing
// directory, and must pass `clamp_or_refuse_root` (so a strict ancestor of
// `$HOME` and sensitive system paths are refused exactly like daemon startup).
// On success `out` is set and the returned optional is empty; on failure it
// carries the user-facing reason.
[[nodiscard]] std::optional<std::string> resolve_session_directory(
    std::string_view             raw,
    const std::filesystem::path& active_root,
    const std::filesystem::path& home,
    std::filesystem::path&       out);

// 11-m2-errata §6 (D17): the per-process boot nonce. Minted EXACTLY ONCE at
// daemon startup (04 §3.3 step 3), after chdir, before store open; a UUIDv4
// (03 §9.7 / 02 §5.2) stored in `HostIdentity.boot_id` and read by reference
// everywhere else. The adapters are one-way and never mint.
[[nodiscard]] BootId mint_boot_id();
[[nodiscard]] HostBootId to_host_boot_id(const BootId& boot_id);
[[nodiscard]] BootId to_boot_id(const HostBootId& boot_id);
[[nodiscard]] protocol::HostBootId to_protocol_boot_id(const HostBootId& boot_id);

} // namespace ymh
