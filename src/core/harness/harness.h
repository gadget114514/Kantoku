#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::harness {

// Harness definition (harness-switching spec §2.2). A harness groups the
// system prompt, tool set, permissions, context assembly, compaction and loop
// policy that is used for a session (or a turn within one).
struct HarnessPrompt {
  // Built-in template name (coding/design/supervisor, ".md" accepted) or a
  // path relative to the workspace.
  std::string template_name;
  bool include_skills_index = true;
  bool include_tool_summary = true;
};

struct HarnessTools {
  std::vector<std::string> allow;  // glob patterns; empty means every tool
  std::vector<std::string> deny;   // applied after allow
};

enum class WritePermission { None, Scoped, Session };
enum class ExecPermission { None, ReadOnly, Full };

struct HarnessPermissions {
  WritePermission write = WritePermission::Session;
  // Workspace-relative paths or ${variable} references used when write is
  // Scoped.
  std::vector<std::string> write_scope;
  ExecPermission exec = ExecPermission::Full;
};

struct HarnessContext {
  bool brief = false;
  std::string foreign_tool_blocks = "keep";  // keep | summarize
  std::string topic_shift = "suggest";       // off | suggest
};

struct HarnessCompaction {
  double trigger_ratio = 0.75;
  std::size_t keep_recent_messages = 6;
  std::string summary_focus = "decisions";  // decisions | code_changes | progress
};

struct HarnessLoop {
  int max_turns = 12;
  bool one_action_per_turn = false;
  int max_consecutive_same_action = 0;  // 0 disables the check
};

struct HarnessUi {
  std::string color;
  std::string icon;
  int order = 0;
};

struct HarnessDefinition {
  int schema_version = 1;
  std::string id;
  std::string label;
  std::string extends;
  std::string driver = "agent";  // agent | supervisor
  std::string model_role = "default";
  HarnessPrompt prompt;
  HarnessTools tools;
  HarnessPermissions permissions;
  HarnessContext context;
  HarnessCompaction compaction;
  HarnessLoop loop;
  HarnessUi ui;
};

// Parses and validates one harness document (schema_version, id pattern and
// enum values). Returns std::nullopt and fills `error` on failure.
std::optional<HarnessDefinition> parse_harness(const nlohmann::json& document,
                                              std::string* error);

// Field-level merge used for overrides and `extends`: nested objects merge
// recursively while scalars and arrays from `overlay` replace the base value.
nlohmann::json merge_harness_json(const nlohmann::json& base,
                                  const nlohmann::json& overlay);

// Glob matcher (* and ?) used by the tool allow/deny lists. The special
// pattern "mcp:*" matches the unified MCP tool and every expanded MCP tool
// (names starting with "mcp", "mcp_" or "mcp:").
bool tool_pattern_matches(std::string_view pattern, std::string_view name);

}  // namespace kantoku::harness
