#pragma once

// The Shift+Tab permission-mode cycle. ymh has three safe, non-redundant
// modes; dangerous/full-access sandbox modes are never entered by the cycle.

#include <cstdint>
#include <string_view>

namespace ymh::ui {

enum class PermissionMode : std::uint8_t {
    Build,
    Plan,
    ReadOnly,
    // Deployment baseline only; the cycle never enters it, but the status line
    // must not mislabel it as "build".
    DangerFullAccess,
};

[[nodiscard]] inline PermissionMode permission_mode_from(bool              plan_active,
                                                         std::string_view sandbox_mode) {
    if (plan_active) {
        return PermissionMode::Plan;
    }
    if (sandbox_mode == "read-only") {
        return PermissionMode::ReadOnly;
    }
    if (sandbox_mode == "danger-full-access" || sandbox_mode == "unrestricted") {
        return PermissionMode::DangerFullAccess;
    }
    return PermissionMode::Build;
}

// A read-only deployment baseline can never be widened by Shift+Tab; in that
// case the cycle only toggles read-only and plan (with the sandbox unchanged).
[[nodiscard]] inline PermissionMode next_permission_mode(PermissionMode mode,
                                                         bool workspace_write_allowed) {
    if (!workspace_write_allowed) {
        return mode == PermissionMode::ReadOnly ? PermissionMode::Plan
                                                : PermissionMode::ReadOnly;
    }
    switch (mode) {
        case PermissionMode::Build:            return PermissionMode::Plan;
        case PermissionMode::Plan:             return PermissionMode::ReadOnly;
        case PermissionMode::ReadOnly:         return PermissionMode::Build;
        case PermissionMode::DangerFullAccess: return PermissionMode::Build;
    }
    return PermissionMode::Build;
}

[[nodiscard]] inline PermissionMode next_permission_mode(PermissionMode mode) {
    return next_permission_mode(mode, /*workspace_write_allowed=*/true);
}

[[nodiscard]] inline std::string_view permission_mode_name(PermissionMode mode) {
    switch (mode) {
        case PermissionMode::Build:            return "build";
        case PermissionMode::Plan:             return "plan";
        case PermissionMode::ReadOnly:         return "read-only";
        case PermissionMode::DangerFullAccess: return "danger";
    }
    return "build";
}

} // namespace ymh::ui
