#include "core/tools/tool_registry.h"

#include <algorithm>
#include <utility>

namespace kantoku::tools {

void ToolRegistry::add(ToolDefinition definition) {
  if (definition.name.empty()) {
    return;
  }
  const auto existing =
      std::find_if(tools_.begin(), tools_.end(), [&](const ToolDefinition& tool) {
        return tool.name == definition.name;
      });
  if (existing != tools_.end()) {
    *existing = std::move(definition);
    return;
  }
  tools_.push_back(std::move(definition));
}

const ToolDefinition* ToolRegistry::find(std::string_view name) const {
  for (const auto& tool : tools_) {
    if (tool.name == name) {
      return &tool;
    }
  }
  return nullptr;
}

std::vector<llm::LlmTool> ToolRegistry::definitions() const {
  std::vector<llm::LlmTool> result;
  result.reserve(tools_.size());
  for (const auto& tool : tools_) {
    llm::LlmTool definition;
    definition.name = tool.name;
    definition.description = tool.description;
    definition.parameters = tool.parameters;
    result.push_back(std::move(definition));
  }
  return result;
}

ToolResult ToolRegistry::invoke(const std::string& name,
                                const nlohmann::json& arguments,
                                const ToolContext& context) const {
  const ToolDefinition* tool = find(name);
  if (tool == nullptr) {
    return ToolResult::failure("unknown tool: " + name, "unknown_tool");
  }
  if (!tool->handler) {
    return ToolResult::failure("tool has no handler: " + name,
                               "tool_unavailable");
  }
  try {
    return tool->handler(arguments, context);
  } catch (const std::exception& exception) {
    return ToolResult::failure(exception.what(), "tool_exception");
  }
}

}  // namespace kantoku::tools
