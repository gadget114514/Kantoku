#pragma once

#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"

namespace kantoku::tools {

// Dependencies for the session-graph tools exposed to coding/design agents.
//
// `handle` must be thread-safe: agents run on a worker thread while the GUI or
// RPC loop may be mutating the SessionManager.  In the desktop/CLI hosts this
// is wired to RpcDispatcher::session_action(), which serializes with the
// dispatcher's state mutex.
struct SessionToolDeps {
  std::function<nlohmann::json(const std::string& action,
                               const nlohmann::json& params)>
      handle;
};

// Tools for the session graph exposed to coding/design agents.  The single
// `session` tool currently supports the `publish` subcommand; future session
// operations can be added behind the same action switch without growing the
// tool list.
std::vector<ToolDefinition> make_session_tools(SessionToolDeps deps);

void register_session_tools(ToolRegistry& registry, SessionToolDeps deps);

}  // namespace kantoku::tools
