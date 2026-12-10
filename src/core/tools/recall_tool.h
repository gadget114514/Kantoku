#pragma once

#include <memory>

#include <nlohmann/json.hpp>

#include "core/recall/recall.h"
#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"

namespace kantoku::tools {

nlohmann::json memory_query_parameters();

// Returns a ToolDefinition whose handler searches the shared RecallService.
ToolDefinition make_memory_query_tool(
    std::shared_ptr<recall::RecallService> service);

void register_memory_query(ToolRegistry& registry,
                           std::shared_ptr<recall::RecallService> service);

// Direct entry point used by tests and callers that already hold a service.
ToolResult memory_query(recall::RecallService& service,
                        const nlohmann::json& arguments);

}  // namespace kantoku::tools
