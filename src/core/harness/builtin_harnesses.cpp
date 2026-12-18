#include "core/harness/builtin_harnesses.h"

#include <map>
#include <string>
#include <utility>

namespace kantoku::harness {
namespace {

// Built-in definitions (harness-switching spec §2.3). The coding template
// reproduces the wording of agent::build_static_system_prefix(); the tool
// lines are generated from the effective tool registry.

constexpr const char* kSupervisorJson = R"json({
  "schema_version": 1,
  "id": "supervisor",
  "label": "Supervisor",
  "driver": "supervisor",
  "model_role": "supervisor",
  "prompt": {
    "template": "supervisor",
    "include_skills_index": true,
    "include_tool_summary": true
  },
  "tools": {
    "allow": ["read", "write", "edit", "dispatch", "wait", "status",
              "resolve"],
    "deny": []
  },
  "permissions": {
    "write": "scoped",
    "write_scope": ["doc/", "${plan_dir}", "${hancho_instructions}"],
    "exec": "none"
  },
  "context": {
    "brief": true,
    "foreign_tool_blocks": "keep",
    "topic_shift": "off"
  },
  "compaction": {
    "trigger_ratio": 0.75,
    "keep_recent_messages": 6,
    "summary_focus": "progress"
  },
  "loop": {
    "max_turns": 0,
    "one_action_per_turn": true,
    "max_consecutive_same_action": 0
  },
  "ui": { "color": "amber", "icon": "crown", "order": 10 }
})json";

constexpr const char* kDesignJson = R"json({
  "schema_version": 1,
  "id": "design",
  "label": "Design",
  "driver": "agent",
  "model_role": "design",
  "prompt": {
    "template": "design",
    "include_skills_index": true,
    "include_tool_summary": true
  },
  "tools": {
    "allow": ["read", "memory", "skill_load", "mcp", "bash", "suggest_command",
              "write", "edit", "session", "comfyui", "progress"],
    "deny": []
  },
  "permissions": {
    "write": "scoped",
    "write_scope": ["doc/", "${plan_dir}"],
    "exec": "full"
  },
  "context": {
    "brief": false,
    "foreign_tool_blocks": "keep",
    "topic_shift": "suggest"
  },
  "compaction": {
    "trigger_ratio": 0.75,
    "keep_recent_messages": 6,
    "summary_focus": "decisions"
  },
  "loop": {
    "max_turns": 0,
    "one_action_per_turn": false,
    "max_consecutive_same_action": 0
  },
  "ui": { "color": "violet", "icon": "compass", "order": 20 }
})json";

constexpr const char* kCodingJson = R"json({
  "schema_version": 1,
  "id": "coding",
  "label": "Coding",
  "driver": "agent",
  "model_role": "default",
  "prompt": {
    "template": "coding",
    "include_skills_index": true,
    "include_tool_summary": true
  },
  "tools": { "allow": [], "deny": [] },
  "permissions": {
    "write": "session",
    "write_scope": [],
    "exec": "full"
  },
  "context": {
    "brief": false,
    "foreign_tool_blocks": "keep",
    "topic_shift": "suggest"
  },
  "compaction": {
    "trigger_ratio": 0.75,
    "keep_recent_messages": 6,
    "summary_focus": "code_changes"
  },
  "loop": {
    "max_turns": 0,
    "one_action_per_turn": false,
    "max_consecutive_same_action": 0
  },
  "ui": { "color": "teal", "icon": "terminal", "order": 30 }
})json";

constexpr const char* kCodingTemplate =
    "You are Kantoku, a coding and supervisor agent harness.\n"
    "Work one step at a time and prefer tools over speculation.\n"
    "${tools}${workspace}${skills}";

constexpr const char* kDesignTemplate =
    "You are Kantoku, a design and planning agent harness.\n"
    "Investigate the workspace, clarify requirements, and write designs or "
    "specifications before implementation.\n"
    "You may use bash for inspection and analysis. Prefer reading and "
    "analysis over modification; use write/edit for design documents and "
    "plans inside the allowed scope.\n"
    "${tools}${workspace}${skills}";

constexpr const char* kSupervisorTemplate =
    "You are Kantoku, a supervisor agent harness.\n"
    "Decompose goals, dispatch work to worker sessions or Hancho, and monitor "
    "progress. Do not implement work yourself.\n"
    "You have exactly these tools: read, write, edit, dispatch, wait, status, "
    "resolve. write/edit are limited to doc/, the plan folder and (when Hancho "
    "is enabled) .hancho/instructions/.\n"
    "Return EXACTLY ONE action per turn: a single tool call, or a final text "
    "report when the work is done or blocked. Do not poll: after dispatch, "
    "call wait with a timeout_sec and the harness will sleep until the work "
    "finishes.\n"
    "${tools}${workspace}${skills}";

}  // namespace

std::vector<nlohmann::json> builtin_harness_documents() {
  std::vector<nlohmann::json> documents;
  documents.reserve(3);
  for (const char* text : {kSupervisorJson, kDesignJson, kCodingJson}) {
    documents.push_back(nlohmann::json::parse(text));
  }
  return documents;
}

std::vector<HarnessDefinition> builtin_harnesses() {
  std::vector<HarnessDefinition> definitions;
  std::string error;
  for (const auto& document : builtin_harness_documents()) {
    auto definition = parse_harness(document, &error);
    if (definition.has_value()) {
      definitions.push_back(std::move(*definition));
    }
  }
  return definitions;
}

const char* builtin_prompt_template(std::string_view name) {
  static const std::map<std::string_view, const char*> templates = {
      {"coding", kCodingTemplate},
      {"design", kDesignTemplate},
      {"supervisor", kSupervisorTemplate},
  };
  const auto exact = templates.find(name);
  if (exact != templates.end()) {
    return exact->second;
  }
  if (name.size() > 3 && name.substr(name.size() - 3) == ".md") {
    const auto stem = templates.find(name.substr(0, name.size() - 3));
    if (stem != templates.end()) {
      return stem->second;
    }
  }
  return nullptr;
}

}  // namespace kantoku::harness
