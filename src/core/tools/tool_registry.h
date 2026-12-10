#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "core/llm/provider.h"
#include "core/tools/tool.h"

namespace kantoku::tools {

class ToolRegistry {
 public:
  void add(ToolDefinition definition);
  const ToolDefinition* find(std::string_view name) const;
  const std::vector<ToolDefinition>& tools() const { return tools_; }
  bool empty() const { return tools_.empty(); }
  std::size_t size() const { return tools_.size(); }

  std::vector<llm::LlmTool> definitions() const;
  ToolResult invoke(const std::string& name, const nlohmann::json& arguments,
                    const ToolContext& context) const;

 private:
  std::vector<ToolDefinition> tools_;
};

}  // namespace kantoku::tools
