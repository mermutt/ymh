#pragma once

// The `watch` control tool: register a recurring prompt for the current
// session. The daemon creates a dedicated monitor session for the checks, so
// the registering conversation stays clean. The WatchService owns the timer and
// only fires when the monitor is idle. Registered by WorkspaceRuntime after the
// AgentRegistry exists.

#include <memory>

#include "ymh/tools/tool.hpp"

namespace ymh {

class WatchService;

[[nodiscard]] std::unique_ptr<Tool> make_watch_tool(WatchService& service);

} // namespace ymh
