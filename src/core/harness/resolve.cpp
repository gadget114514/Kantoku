#include "core/harness/resolve.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <string_view>
#include <utility>

#include "core/harness/builtin_harnesses.h"
#include "platform/platform.h"

namespace kantoku::harness {
namespace {

std::string lowercase_ascii(std::string_view text) {
  std::string lower(text);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return lower;
}

std::filesystem::path normalize_path(const std::filesystem::path& path) {
  std::error_code code;
  std::filesystem::path absolute = std::filesystem::absolute(path, code);
  if (code) {
    absolute = path;
  }
  std::filesystem::path normalized =
      std::filesystem::weakly_canonical(absolute, code);
  if (code) {
    normalized = absolute.lexically_normal();
  }
  // Drop trailing separators so "doc/" and "doc" compare equal even when the
  // directory does not exist yet.
  while (!normalized.empty() && normalized.filename().empty() &&
         normalized != normalized.root_path() &&
         normalized.has_parent_path()) {
    normalized = normalized.parent_path();
  }
  return normalized;
}

std::string path_key(const std::filesystem::path& path) {
  return lowercase_ascii(normalize_path(path).generic_string());
}

bool path_within(const std::filesystem::path& base,
                 const std::filesystem::path& candidate) {
  const std::string base_key = path_key(base);
  const std::string candidate_key = path_key(candidate);
  if (base_key.empty()) {
    return false;
  }
  if (candidate_key == base_key) {
    return true;
  }
  std::string prefix = base_key;
  if (prefix.back() != '/') {
    prefix.push_back('/');
  }
  return candidate_key.rfind(prefix, 0) == 0;
}

bool contains_path(const std::vector<std::filesystem::path>& paths,
                   const std::filesystem::path& candidate) {
  const std::string key = path_key(candidate);
  for (const auto& path : paths) {
    if (path_key(path) == key) {
      return true;
    }
  }
  return false;
}

std::string expand_variables(
    std::string_view text,
    const std::map<std::string, std::string>& variables) {
  std::string out;
  out.reserve(text.size());
  std::size_t index = 0;
  while (index < text.size()) {
    if (text[index] == '$' && index + 1 < text.size() &&
        text[index + 1] == '{') {
      const std::size_t end = text.find('}', index + 2);
      if (end != std::string_view::npos) {
        const std::string name(text.substr(index + 2, end - index - 2));
        const auto found = variables.find(name);
        if (found != variables.end()) {
          out += found->second;
          index = end + 1;
          continue;
        }
      }
    }
    out.push_back(text[index]);
    ++index;
  }
  return out;
}

std::string replace_all(std::string text, std::string_view needle,
                        std::string_view replacement) {
  std::size_t position = 0;
  while ((position = text.find(needle, position)) != std::string::npos) {
    text.replace(position, needle.size(), replacement);
    position += replacement.size();
  }
  return text;
}

struct CanonicalTool {
  const char* name;
  const char* description;
};

constexpr CanonicalTool kCanonicalTools[] = {
    {"read", "inspect a file with an explicit line range (start_line/end_line)."},
    {"write", "create or overwrite a file in the workspace."},
    {"edit", "replace an exact unique oldText with newText in a file."},
    {"bash", "run a shell command in the workspace."},
    {"mcp",
     "manage MCP servers with action 'list' | 'enable' | 'disable' | "
     "'register'."},
    {"memory", "search workspace logs and session history with action 'query'."},
    {"progress",
     "report user-facing intent and step-by-step plan/progress with action "
     "'set_plan' or 'update_step'."},
    {"suggest",
     "recommend a shell command for the user to run from a chat card."},
    {"skill_load", "load a skill's full instructions by name."},
    {"session",
     "publish session output to the graph with action 'publish'."},
    {"comfyui",
     "list models or generate an image with a local ComfyUI server."},
};

const char* canonical_description(std::string_view name) {
  for (const auto& tool : kCanonicalTools) {
    if (name == tool.name) {
      return tool.description;
    }
  }
  return nullptr;
}

std::string collapse_whitespace(std::string_view text) {
  std::string out;
  bool pending_space = false;
  for (const char c : text) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) {
      out.push_back(' ');
      pending_space = false;
    }
    out.push_back(c);
  }
  return out;
}

std::string render_tool_summary(const tools::ToolRegistry& registry) {
  const auto& tools = registry.tools();
  std::vector<bool> used(tools.size(), false);
  std::vector<std::pair<std::string, std::string>> entries;

  for (const auto& canonical : kCanonicalTools) {
    for (std::size_t index = 0; index < tools.size(); ++index) {
      if (used[index] || tools[index].name != canonical.name) {
        continue;
      }
      used[index] = true;
      entries.emplace_back(canonical.name, canonical.description);
    }
  }
  for (std::size_t index = 0; index < tools.size(); ++index) {
    if (used[index]) {
      continue;
    }
    std::string description = collapse_whitespace(tools[index].description);
    if (description.empty()) {
      description = "tool";
    }
    entries.emplace_back(tools[index].name, std::move(description));
  }

  static constexpr const char* kCoreNames[] = {"read",  "write",  "edit",
                                               "bash",  "mcp",    "memory"};
  bool core_set = entries.size() == 6;
  if (core_set) {
    for (const char* name : kCoreNames) {
      const bool found = std::any_of(
          entries.begin(), entries.end(),
          [name](const auto& entry) { return entry.first == name; });
      if (!found) {
        core_set = false;
        break;
      }
    }
  }

  std::ostringstream out;
  if (core_set) {
    out << "Core tools (6 domains):\n";
  } else {
    out << "Tools (" << entries.size() << "):\n";
  }
  for (const auto& [name, description] : entries) {
    out << "- " << name << ": " << description << "\n";
  }
  return out.str();
}

std::string render_skills_index(const std::vector<std::string>& lines) {
  std::ostringstream out;
  out << "Skills (use 'read' on the listed path when a skill applies):\n";
  if (lines.empty()) {
    out << "- (none)\n";
  } else {
    for (const auto& line : lines) {
      out << "- " << line << "\n";
    }
  }
  return out.str();
}

std::string load_template(const HarnessDefinition& definition,
                          const ResolveInputs& inputs) {
  const std::string& name = definition.prompt.template_name;
  if (const char* builtin = builtin_prompt_template(name); builtin != nullptr) {
    return builtin;
  }
  if (name.empty()) {
    return {};
  }
  std::filesystem::path candidate = platform::path_from_utf8(name);
  if (candidate.is_relative() && !inputs.workspace.empty()) {
    candidate = inputs.workspace / candidate;
  }
  std::ifstream stream(candidate, std::ios::binary);
  if (stream) {
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
  }
  // Not a built-in name and not a readable path: treat the value as literal
  // template text so inline templates keep working.
  return name;
}

bool tool_allowed(const HarnessTools& spec, std::string_view name) {
  bool allowed = spec.allow.empty();
  for (const auto& pattern : spec.allow) {
    if (tool_pattern_matches(pattern, name)) {
      allowed = true;
      break;
    }
  }
  if (!allowed) {
    return false;
  }
  for (const auto& pattern : spec.deny) {
    if (tool_pattern_matches(pattern, name)) {
      return false;
    }
  }
  return true;
}

std::vector<std::filesystem::path> scoped_write_dirs(
    const HarnessDefinition& definition, const ResolveInputs& inputs) {
  std::vector<std::filesystem::path> scopes;
  for (const auto& raw : definition.permissions.write_scope) {
    const std::string expanded = expand_variables(raw, inputs.variables);
    if (expanded.empty() || expanded.find("${") != std::string::npos) {
      // Unresolved variables do not grant a literal "${name}" directory.
      continue;
    }
    std::filesystem::path path = platform::path_from_utf8(expanded);
    if (path.is_relative()) {
      path = inputs.workspace / path;
    }
    scopes.push_back(normalize_path(path));
  }

  std::vector<std::filesystem::path> result;
  for (const auto& scope : scopes) {
    for (const auto& session_dir : inputs.session_write_dirs) {
      if (session_dir.empty()) {
        continue;
      }
      const std::filesystem::path session = normalize_path(session_dir);
      std::filesystem::path intersection;
      if (path_within(session, scope)) {
        intersection = scope;
      } else if (path_within(scope, session)) {
        intersection = session;
      } else {
        continue;
      }
      if (!contains_path(result, intersection)) {
        result.push_back(std::move(intersection));
      }
    }
  }
  return result;
}

}  // namespace

std::string render_system_prefix(const HarnessDefinition& definition,
                                 const ResolveInputs& inputs,
                                 const tools::ToolRegistry& effective_tools) {
  std::string text = load_template(definition, inputs);

  const bool has_tools_marker = text.find("${tools}") != std::string::npos;
  const bool has_skills_marker = text.find("${skills}") != std::string::npos;
  const bool has_workspace_marker =
      text.find("${workspace}") != std::string::npos;

  const std::string tools_block =
      definition.prompt.include_tool_summary ? render_tool_summary(effective_tools)
                                            : std::string();
  const std::string skills_block = definition.prompt.include_skills_index
                                       ? render_skills_index(inputs.skill_index_lines)
                                       : std::string();
  const std::string workspace_line =
      inputs.workspace.empty()
          ? std::string()
          : "Workspace: " + platform::path_to_utf8(inputs.workspace) + "\n";

  text = replace_all(text, "${tools}", tools_block);
  text = replace_all(text, "${skills}", skills_block);
  text = replace_all(text, "${workspace}", workspace_line);
  text = expand_variables(text, inputs.variables);

  if (definition.prompt.include_tool_summary && !has_tools_marker) {
    text += tools_block;
  }
  if (!has_workspace_marker && !workspace_line.empty()) {
    text += workspace_line;
  }
  if (definition.prompt.include_skills_index && !has_skills_marker) {
    text += skills_block;
  }
  return text;
}

ResolvedHarness resolve(const HarnessDefinition& definition,
                        const ResolveInputs& inputs) {
  ResolvedHarness resolved;
  resolved.id = definition.id;
  resolved.driver = definition.driver;
  resolved.model_role = definition.model_role;

  resolved.permissions.read_dirs = inputs.session_read_dirs;
  resolved.permissions.denied_dirs = inputs.session_denied_dirs;
  // The private secrets folder is denied for every run and harness, no matter
  // what the session permission tree says (deny wins in the tool layer).
  platform::append_private_dir_deny(&resolved.permissions.denied_dirs);
  resolved.permissions.write = definition.permissions.write;
  resolved.permissions.exec = definition.permissions.exec;
  resolved.permissions.allow_outside_path =
      definition.permissions.write != WritePermission::None;
  switch (definition.permissions.write) {
    case WritePermission::None:
      resolved.permissions.write_dirs.clear();
      break;
    case WritePermission::Session:
      resolved.permissions.write_dirs = inputs.session_write_dirs;
      break;
    case WritePermission::Scoped:
      resolved.permissions.write_dirs = scoped_write_dirs(definition, inputs);
      resolved.permissions.write_scope_empty =
          resolved.permissions.write_dirs.empty();
      break;
  }

  const bool write_disabled =
      definition.permissions.write == WritePermission::None ||
      resolved.permissions.write_scope_empty;
  if (inputs.all_tools != nullptr) {
    for (const auto& tool : inputs.all_tools->tools()) {
      if (!tool_allowed(definition.tools, tool.name)) {
        continue;
      }
      if (definition.permissions.exec == ExecPermission::None &&
          tool.name == "bash") {
        continue;
      }
      if (write_disabled &&
          (tool.writes_files || tool.name == "write" || tool.name == "edit")) {
        continue;
      }
      resolved.tools.add(tool);
    }
  }

  resolved.compaction.trigger_ratio = definition.compaction.trigger_ratio;
  resolved.compaction.keep_recent_messages =
      definition.compaction.keep_recent_messages;
  resolved.summary_focus = definition.compaction.summary_focus;

  resolved.loop.max_turns = definition.loop.max_turns;
  resolved.loop.one_action_per_turn = definition.loop.one_action_per_turn;
  resolved.loop.max_consecutive_same_action =
      definition.loop.max_consecutive_same_action;

  resolved.system_prefix =
      render_system_prefix(definition, inputs, resolved.tools);
  return resolved;
}

}  // namespace kantoku::harness
