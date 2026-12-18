#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::tools {

struct ToolContext {
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  std::string session_id;
  std::vector<std::filesystem::path> allowed_dirs;
  std::vector<std::filesystem::path> allowed_read_dirs;
  std::vector<std::filesystem::path> allowed_write_dirs;
  std::vector<std::filesystem::path> denied_dirs;
  // True when the run is in Plan mode: MCP state changes are denied and
  // tools flagged allow_in_plan remain available.
  bool plan_mode = false;
  // True in Plan and Readonly modes: bash accepts only whitelisted read-only
  // inspection commands.
  bool read_only_shell = false;
  std::function<bool(const std::string& tool,
                     const std::filesystem::path& target_path,
                     const std::string& reason)>
      approve_outside_path;
};

struct ToolResult {
  bool ok = true;
  std::string content;
  std::string error;
  std::string error_class;
  std::vector<std::string> next_actions;
  // Set by tools that mutate the caller's session file (for example the
  // `session` publish subcommand).  The agent loop reloads its Session from
  // disk before appending the tool result so the new entry continues the
  // active leaf instead of branching around it.
  bool refresh_session = false;

  static ToolResult success(std::string content);
  static ToolResult failure(std::string error, std::string error_class = {});
  static ToolResult failure(std::string error, std::string error_class,
                            std::vector<std::string> next_actions);
  nlohmann::json to_json() const;

  // Normalized error text handed back to the model (design §3.4).
  std::string render_error() const;
};

using ToolHandler =
    std::function<ToolResult(const nlohmann::json& arguments,
                             const ToolContext& context)>;

struct ToolDefinition {
  std::string name;
  std::string description;
  nlohmann::json parameters = nlohmann::json::object();
  ToolHandler handler;
  // Non-empty when the tool is supplied by a plugin. The runtime enables it
  // unless config.json `plugins.<plugin>.enabled` says otherwise; the default
  // comes from plugin_enabled_by_default.
  std::string plugin;
  bool plugin_enabled_by_default = true;
  // Safety metadata used by session modes:
  //   writes_files  -> removed in readonly mode (and when write is none)
  //   side_effects  -> removed in readonly and plan modes
  //   allow_in_plan -> keeps a side-effect/write tool available in plan mode
  //                    (it is still removed in readonly mode)
  //   allow_in_readonly -> explicit readonly-mode allowlist opt-in
  //                        (file-writing tools are still rejected)
  bool writes_files = false;
  bool side_effects = false;
  bool allow_in_plan = false;
  bool allow_in_readonly = false;
};

}  // namespace kantoku::tools
