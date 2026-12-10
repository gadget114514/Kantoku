#pragma once

#include <vector>

#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"

namespace kantoku::mcp {

class McpManager;

// The `mcp_enable` tool. When a registry is given, tools of the enabled server
// are appended to it so the LLM can call them on the next turn.
tools::ToolDefinition make_mcp_enable_tool(McpManager& manager,
                                          tools::ToolRegistry* registry);

tools::ToolDefinition make_mcp_register_tool(McpManager& manager,
                                            tools::ToolRegistry* registry);

// One tool definition per currently expanded MCP tool.
std::vector<tools::ToolDefinition> make_mcp_expanded_tool_definitions(
    McpManager& manager);

void register_mcp_tools(tools::ToolRegistry& registry, McpManager& manager);

}  // namespace kantoku::mcp
