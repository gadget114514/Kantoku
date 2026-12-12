#include "core/harness/harness.h"

#include <cstdint>
#include <initializer_list>
#include <utility>

namespace kantoku::harness {
namespace {

using nlohmann::json;

bool valid_id(std::string_view id) {
  if (id.empty()) {
    return false;
  }
  for (const char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool read_string(const json& node, const char* key, std::string* out,
                 std::string* error, const std::string& path) {
  const auto it = node.find(key);
  if (it == node.end() || it->is_null()) {
    return true;
  }
  if (!it->is_string()) {
    *error = path + "." + key + " must be a string";
    return false;
  }
  *out = it->get<std::string>();
  return true;
}

bool read_bool(const json& node, const char* key, bool* out,
               std::string* error, const std::string& path) {
  const auto it = node.find(key);
  if (it == node.end() || it->is_null()) {
    return true;
  }
  if (!it->is_boolean()) {
    *error = path + "." + key + " must be a boolean";
    return false;
  }
  *out = it->get<bool>();
  return true;
}

bool read_int(const json& node, const char* key, std::int64_t* out,
              std::string* error, const std::string& path) {
  const auto it = node.find(key);
  if (it == node.end() || it->is_null()) {
    return true;
  }
  if (!it->is_number_integer()) {
    *error = path + "." + key + " must be an integer";
    return false;
  }
  *out = it->get<std::int64_t>();
  return true;
}

bool read_double(const json& node, const char* key, double* out,
                 std::string* error, const std::string& path) {
  const auto it = node.find(key);
  if (it == node.end() || it->is_null()) {
    return true;
  }
  if (!it->is_number()) {
    *error = path + "." + key + " must be a number";
    return false;
  }
  *out = it->get<double>();
  return true;
}

bool read_string_array(const json& node, const char* key,
                       std::vector<std::string>* out, std::string* error,
                       const std::string& path) {
  const auto it = node.find(key);
  if (it == node.end() || it->is_null()) {
    return true;
  }
  if (!it->is_array()) {
    *error = path + "." + key + " must be an array of strings";
    return false;
  }
  std::vector<std::string> values;
  values.reserve(it->size());
  for (const auto& item : *it) {
    if (!item.is_string()) {
      *error = path + "." + key + " entries must be strings";
      return false;
    }
    values.push_back(item.get<std::string>());
  }
  *out = std::move(values);
  return true;
}

bool read_enum(const json& node, const char* key,
               std::initializer_list<std::string_view> allowed,
               std::string* out, std::string* error, const std::string& path) {
  const auto it = node.find(key);
  if (it == node.end() || it->is_null()) {
    return true;
  }
  if (!it->is_string()) {
    *error = path + "." + key + " must be a string";
    return false;
  }
  const std::string value = it->get<std::string>();
  for (const std::string_view candidate : allowed) {
    if (candidate == value) {
      *out = value;
      return true;
    }
  }
  std::string joined;
  for (const std::string_view candidate : allowed) {
    if (!joined.empty()) {
      joined += "|";
    }
    joined += candidate;
  }
  *error = path + "." + key + " must be one of " + joined;
  return false;
}

std::string_view write_permission_name(WritePermission value) {
  switch (value) {
    case WritePermission::None:
      return "none";
    case WritePermission::Scoped:
      return "scoped";
    case WritePermission::Session:
      return "session";
  }
  return "session";
}

std::string_view exec_permission_name(ExecPermission value) {
  switch (value) {
    case ExecPermission::None:
      return "none";
    case ExecPermission::ReadOnly:
      return "read_only";
    case ExecPermission::Full:
      return "full";
  }
  return "full";
}

}  // namespace

std::optional<HarnessDefinition> parse_harness(const json& document,
                                              std::string* error) {
  std::string message;
  auto fail = [&]() -> std::optional<HarnessDefinition> {
    if (error != nullptr) {
      *error = message;
    }
    return std::nullopt;
  };
  auto read_section = [&](const char* name, const json** out) -> bool {
    const auto it = document.find(name);
    if (it == document.end() || it->is_null()) {
      return false;
    }
    if (!it->is_object()) {
      message = std::string(name) + " must be an object";
      return false;
    }
    *out = &*it;
    return true;
  };

  if (!document.is_object()) {
    message = "harness definition must be a JSON object";
    return fail();
  }

  HarnessDefinition def;

  if (document.contains("schema_version")) {
    const auto& version = document.at("schema_version");
    if (!version.is_number_integer() || version.get<std::int64_t>() != 1) {
      message = "schema_version must be 1";
      return fail();
    }
    def.schema_version = 1;
  }

  if (!document.contains("id") || !document.at("id").is_string()) {
    message = "id is required and must be a string";
    return fail();
  }
  def.id = document.at("id").get<std::string>();
  if (!valid_id(def.id)) {
    message = "id '" + def.id + "' must match [a-z0-9_-]+";
    return fail();
  }

  if (!read_string(document, "label", &def.label, &message, "harness")) {
    return fail();
  }
  if (!read_string(document, "extends", &def.extends, &message, "harness")) {
    return fail();
  }
  std::string driver = def.driver;
  if (!read_enum(document, "driver", {"agent", "supervisor"}, &driver, &message,
                 "harness")) {
    return fail();
  }
  def.driver = driver;
  if (!read_string(document, "model_role", &def.model_role, &message,
                   "harness")) {
    return fail();
  }

  const json* section = nullptr;
  if (read_section("prompt", &section)) {
    if (!read_string(*section, "template", &def.prompt.template_name, &message,
                     "prompt")) {
      return fail();
    }
    if (!read_bool(*section, "include_skills_index",
                   &def.prompt.include_skills_index, &message, "prompt")) {
      return fail();
    }
    if (!read_bool(*section, "include_tool_summary",
                   &def.prompt.include_tool_summary, &message, "prompt")) {
      return fail();
    }
  } else if (!message.empty()) {
    return fail();
  }

  section = nullptr;
  if (read_section("tools", &section)) {
    if (!read_string_array(*section, "allow", &def.tools.allow, &message,
                           "tools")) {
      return fail();
    }
    if (!read_string_array(*section, "deny", &def.tools.deny, &message,
                           "tools")) {
      return fail();
    }
  } else if (!message.empty()) {
    return fail();
  }

  section = nullptr;
  if (read_section("permissions", &section)) {
    std::string write = std::string(write_permission_name(def.permissions.write));
    if (!read_enum(*section, "write", {"none", "scoped", "session"}, &write,
                   &message, "permissions")) {
      return fail();
    }
    if (write == "none") {
      def.permissions.write = WritePermission::None;
    } else if (write == "scoped") {
      def.permissions.write = WritePermission::Scoped;
    } else {
      def.permissions.write = WritePermission::Session;
    }
    if (!read_string_array(*section, "write_scope",
                           &def.permissions.write_scope, &message,
                           "permissions")) {
      return fail();
    }
    std::string exec = std::string(exec_permission_name(def.permissions.exec));
    if (!read_enum(*section, "exec", {"none", "read_only", "full"}, &exec,
                   &message, "permissions")) {
      return fail();
    }
    if (exec == "none") {
      def.permissions.exec = ExecPermission::None;
    } else if (exec == "read_only") {
      def.permissions.exec = ExecPermission::ReadOnly;
    } else {
      def.permissions.exec = ExecPermission::Full;
    }
  } else if (!message.empty()) {
    return fail();
  }

  section = nullptr;
  if (read_section("context", &section)) {
    if (!read_bool(*section, "brief", &def.context.brief, &message, "context")) {
      return fail();
    }
    if (!read_enum(*section, "foreign_tool_blocks", {"keep", "summarize"},
                   &def.context.foreign_tool_blocks, &message, "context")) {
      return fail();
    }
    if (!read_enum(*section, "topic_shift", {"off", "suggest"},
                   &def.context.topic_shift, &message, "context")) {
      return fail();
    }
  } else if (!message.empty()) {
    return fail();
  }

  section = nullptr;
  if (read_section("compaction", &section)) {
    if (!read_double(*section, "trigger_ratio",
                     &def.compaction.trigger_ratio, &message, "compaction")) {
      return fail();
    }
    std::int64_t keep =
        static_cast<std::int64_t>(def.compaction.keep_recent_messages);
    if (!read_int(*section, "keep_recent_messages", &keep, &message,
                  "compaction")) {
      return fail();
    }
    if (keep < 0) {
      message = "compaction.keep_recent_messages must be >= 0";
      return fail();
    }
    def.compaction.keep_recent_messages = static_cast<std::size_t>(keep);
    if (!read_enum(*section, "summary_focus",
                   {"decisions", "code_changes", "progress"},
                   &def.compaction.summary_focus, &message, "compaction")) {
      return fail();
    }
  } else if (!message.empty()) {
    return fail();
  }
  if (!(def.compaction.trigger_ratio > 0.0) ||
      def.compaction.trigger_ratio > 1.0) {
    message = "compaction.trigger_ratio must be in (0, 1]";
    return fail();
  }

  section = nullptr;
  if (read_section("loop", &section)) {
    std::int64_t max_turns = def.loop.max_turns;
    if (!read_int(*section, "max_turns", &max_turns, &message, "loop")) {
      return fail();
    }
    if (max_turns < 0) {
      message = "loop.max_turns must be >= 0";
      return fail();
    }
    def.loop.max_turns = static_cast<int>(max_turns);
    if (!read_bool(*section, "one_action_per_turn",
                   &def.loop.one_action_per_turn, &message, "loop")) {
      return fail();
    }
    std::int64_t consecutive = def.loop.max_consecutive_same_action;
    if (!read_int(*section, "max_consecutive_same_action", &consecutive,
                  &message, "loop")) {
      return fail();
    }
    if (consecutive < 0) {
      message = "loop.max_consecutive_same_action must be >= 0";
      return fail();
    }
    def.loop.max_consecutive_same_action = static_cast<int>(consecutive);
  } else if (!message.empty()) {
    return fail();
  }

  section = nullptr;
  if (read_section("ui", &section)) {
    if (!read_string(*section, "color", &def.ui.color, &message, "ui")) {
      return fail();
    }
    if (!read_string(*section, "icon", &def.ui.icon, &message, "ui")) {
      return fail();
    }
    std::int64_t order = def.ui.order;
    if (!read_int(*section, "order", &order, &message, "ui")) {
      return fail();
    }
    def.ui.order = static_cast<int>(order);
  } else if (!message.empty()) {
    return fail();
  }

  if (error != nullptr) {
    error->clear();
  }
  return def;
}

json merge_harness_json(const json& base, const json& overlay) {
  if (!base.is_object() || !overlay.is_object()) {
    return overlay;
  }
  json merged = base;
  for (auto it = overlay.begin(); it != overlay.end(); ++it) {
    const auto found = merged.find(it.key());
    if (found != merged.end() && found->is_object() && it->is_object()) {
      *found = merge_harness_json(*found, *it);
    } else {
      merged[it.key()] = *it;
    }
  }
  return merged;
}

namespace {

bool glob_match(std::string_view pattern, std::string_view text) {
  std::size_t pattern_index = 0;
  std::size_t text_index = 0;
  std::size_t star = std::string_view::npos;
  std::size_t star_text = 0;
  while (text_index < text.size()) {
    if (pattern_index < pattern.size() &&
        (pattern[pattern_index] == '?' ||
         pattern[pattern_index] == text[text_index])) {
      ++pattern_index;
      ++text_index;
    } else if (pattern_index < pattern.size() &&
               pattern[pattern_index] == '*') {
      star = pattern_index++;
      star_text = text_index;
    } else if (star != std::string_view::npos) {
      pattern_index = star + 1;
      text_index = ++star_text;
    } else {
      return false;
    }
  }
  while (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
    ++pattern_index;
  }
  return pattern_index == pattern.size();
}

}  // namespace

bool tool_pattern_matches(std::string_view pattern, std::string_view name) {
  if (pattern == "mcp:*") {
    // MCP tools are named "mcp", "mcp_enable", ... and
    // "mcp__<server>__<tool>" (see core/mcp/mcp_types.cpp), so ':' never
    // appears in the name itself.
    return name == "mcp" || name.rfind("mcp_", 0) == 0 ||
           name.rfind("mcp:", 0) == 0;
  }
  return glob_match(pattern, name);
}

}  // namespace kantoku::harness
