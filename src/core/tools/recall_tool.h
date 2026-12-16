#pragma once

#include <memory>

#include <nlohmann/json.hpp>

#include "core/recall/recall.h"
#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"

namespace kantoku::tools {

nlohmann::json memory_tool_parameters();

// Returns the `memory` ToolDefinition. The `query` subcommand searches the
// shared RecallService.
ToolDefinition make_memory_tool(
    std::shared_ptr<recall::RecallService> service);

void register_memory_tool(ToolRegistry& registry,
                          std::shared_ptr<recall::RecallService> service);

// Direct entry point used by tests and callers that already hold a service.
ToolResult memory_tool(recall::RecallService& service,
                       const nlohmann::json& arguments);

}  // namespace kantoku::tools
