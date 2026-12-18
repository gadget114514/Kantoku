#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"

namespace kantoku::tools {

struct BuiltinToolOptions {
  std::size_t read_max_lines = 200;
  std::filesystem::path skills_dir;
};

struct SkillIndexEntry {
  std::string name;
  std::string description;
  std::filesystem::path path;
};

std::vector<SkillIndexEntry> scan_skills(const std::filesystem::path& directory);
std::string format_skill_index(const std::vector<SkillIndexEntry>& entries);
std::vector<std::string> skill_index_lines(
    const std::vector<SkillIndexEntry>& entries);

ToolResult skill_load_tool(const nlohmann::json& arguments,
                           const ToolContext& context,
                           const BuiltinToolOptions& options);
nlohmann::json progress_parameters();
ToolResult progress_tool(const nlohmann::json& arguments);

std::vector<ToolDefinition> make_builtin_tools(
    const BuiltinToolOptions& options);
void register_builtin_tools(ToolRegistry& registry,
                            const BuiltinToolOptions& options);

}  // namespace kantoku::tools
