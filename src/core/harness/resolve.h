#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "core/agent/agent_config.h"
#include "core/harness/harness.h"
#include "core/tools/tool_registry.h"

namespace kantoku::harness {

struct ResolveInputs {
  const tools::ToolRegistry* all_tools = nullptr;
  std::filesystem::path workspace;
  std::vector<std::string> skill_index_lines;
  std::vector<std::filesystem::path> session_read_dirs;
  std::vector<std::filesystem::path> session_write_dirs;
  std::vector<std::filesystem::path> session_denied_dirs;
  // Values for ${name} references (for example plan_dir).
  std::map<std::string, std::string> variables;
};

// Effective permissions for one turn: the session permission tree narrowed by
// the harness (harness-switching spec §3).
struct PermissionSet {
  std::vector<std::filesystem::path> read_dirs;
  std::vector<std::filesystem::path> write_dirs;
  std::vector<std::filesystem::path> denied_dirs;
  WritePermission write = WritePermission::Session;
  ExecPermission exec = ExecPermission::Full;
  // True when write is Scoped and the intersection with the session write
  // dirs is empty. The tool layer treats an empty write list as
  // workspace-wide, so callers must treat this as "writes denied".
  bool write_scope_empty = false;
  // False for write: none; approve_outside_path must then always be denied.
  bool allow_outside_path = true;
};

struct LoopSettings {
  int max_turns = 12;
  bool one_action_per_turn = false;
  int max_consecutive_same_action = 0;
};

// Effective configuration for one turn (spec §4).
struct ResolvedHarness {
  std::string id;
  std::string driver;
  std::string model_role;
  std::string system_prefix;
  tools::ToolRegistry tools;
  PermissionSet permissions;
  agent::CompactionSettings compaction;
  std::string summary_focus;
  LoopSettings loop;
};

// Renders the harness system prefix: template + workspace + tool summary from
// the effective tools + skills index. The prefix is stable for a given
// harness (Prefix Stability).
std::string render_system_prefix(const HarnessDefinition& definition,
                                 const ResolveInputs& inputs,
                                 const tools::ToolRegistry& effective_tools);

// Pure function producing the effective settings for one turn.
ResolvedHarness resolve(const HarnessDefinition& definition,
                        const ResolveInputs& inputs);

}  // namespace kantoku::harness
