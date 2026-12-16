#include "core/tools/builtin_tools.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

#include "core/exec/log_store.h"
#include "core/exec/process.h"
#include "core/exec/projection.h"
#include "core/exec/text.h"
#include "platform/platform.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kantoku::tools {
namespace {

std::string read_json_string(const nlohmann::json& arguments, const char* key) {
  if (!arguments.is_object()) {
    return {};
  }
  const auto it = arguments.find(key);
  if (it == arguments.end() || it->is_null()) {
    return {};
  }
  if (it->is_string()) {
    return it->get<std::string>();
  }
  return {};
}

bool has_json_value(const nlohmann::json& arguments, const char* key) {
  return arguments.is_object() && arguments.contains(key) &&
         !arguments.at(key).is_null();
}

std::optional<std::int64_t> read_json_int(const nlohmann::json& arguments,
                                          const char* key) {
  if (!has_json_value(arguments, key)) {
    return std::nullopt;
  }
  const auto& value = arguments.at(key);
  if (!value.is_number()) {
    return std::nullopt;
  }
  return value.get<std::int64_t>();
}

std::string lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

std::string trim_whitespace(std::string value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return {};
  }
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

bool valid_progress_status(const std::string& status) {
  return status == "pending" || status == "in_progress" ||
         status == "done" || status == "blocked";
}

std::string normalize_for_compare(const std::filesystem::path& path) {
  std::string text = platform::path_to_utf8(path.lexically_normal());
  return lowercase(text);
}

bool path_within(const std::filesystem::path& base,
                 const std::filesystem::path& candidate) {
  const std::string base_text = normalize_for_compare(base);
  std::string candidate_text = normalize_for_compare(candidate);
  if (base_text.empty()) {
    return false;
  }
  if (candidate_text == base_text) {
    return true;
  }
  const char separator =
      static_cast<char>(std::filesystem::path::preferred_separator);
  std::string base_prefix = base_text;
  if (base_prefix.back() != '/' && base_prefix.back() != '\\') {
    base_prefix.push_back(separator);
  }
  candidate_text.push_back(separator);
  return candidate_text.rfind(base_prefix, 0) == 0;
}

std::string relative_or_absolute(const std::filesystem::path& base,
                                 const std::filesystem::path& candidate) {
  std::error_code code;
  const auto relative = std::filesystem::relative(candidate, base, code);
  if (!code && !relative.empty()) {
    return platform::path_to_utf8(relative);
  }
  return platform::path_to_utf8(candidate);
}

std::vector<std::string> split_lines(std::string_view text) {
  std::vector<std::string> lines;
  std::string current;
  for (char c : text) {
    if (c == '\n') {
      if (!current.empty() && current.back() == '\r') {
        current.pop_back();
      }
      lines.push_back(current);
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) {
    if (current.back() == '\r') {
      current.pop_back();
    }
    lines.push_back(current);
  }
  return lines;
}

std::string first_description_line(std::string_view text) {
  std::istringstream stream{std::string(text)};
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    std::size_t start = 0;
    while (start < line.size() &&
           (line[start] == ' ' || line[start] == '\t' || line[start] == '#')) {
      ++start;
    }
    if (start >= line.size()) {
      continue;
    }
    std::string description = line.substr(start);
    if (description.size() > 120) {
      description = exec::truncate_utf8_head(description, 120) + "...";
    }
    return description;
  }
  return {};
}

std::string read_prefix(const std::filesystem::path& path,
                        std::size_t bytes = 4096) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  std::string buffer(bytes, '\0');
  stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  buffer.resize(static_cast<std::size_t>(stream.gcount()));
  return buffer;
}

nlohmann::json read_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       {{"path", {{"type", "string"},
                  {"description", "Path relative to the workspace root."}}},
        {"start_line", {{"type", "integer"}, {"minimum", 1}}},
        {"end_line", {{"type", "integer"}, {"minimum", 1}}}}},
      {"required", nlohmann::json::array({"path"})},
      {"additionalProperties", false}};
}

nlohmann::json skill_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       {{"name", {{"type", "string"},
                  {"description", "Skill name shown in the skill index."}}}}},
      {"required", nlohmann::json::array({"name"})},
      {"additionalProperties", false}};
}

nlohmann::json write_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       {{"path", {{"type", "string"},
                  {"description", "Path to the file to write (relative to workspace or inside it)."}}},
        {"content", {{"type", "string"},
                     {"description", "Full text content to write to the file."}}}}},
      {"required", nlohmann::json::array({"path", "content"})},
      {"additionalProperties", false}};
}

nlohmann::json edit_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       {{"path", {{"type", "string"},
                  {"description", "Path to the file to edit (relative to workspace or inside it)."}}},
        {"oldText", {{"type", "string"},
                     {"description", "Exact text to find and replace (must match uniquely)."}}},
        {"newText", {{"type", "string"},
                     {"description", "Replacement text."}}}}},
      {"required", nlohmann::json::array({"path", "oldText", "newText"})},
      {"additionalProperties", false}};
}

nlohmann::json bash_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       {{"command", {{"type", "string"},
                     {"description", "Shell command to execute in the workspace."}}},
        {"workdir", {{"type", "string"},
                     {"description", "Optional working directory inside the workspace."}}},
        {"timeout_ms", {{"type", "integer"},
                        {"description", "Optional timeout in milliseconds (default 30000)."}}}}},
      {"required", nlohmann::json::array({"command"})},
      {"additionalProperties", false}};
}

nlohmann::json progress_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"action",
            nlohmann::json{
                {"type", "string"},
                {"enum", nlohmann::json::array({"set_plan", "update_step"})},
                {"description",
                 "set_plan declares intent and/or a full plan; update_step "
                 "marks one existing step."}}},
           {"intent",
            nlohmann::json{
                {"type", "string"},
                {"description",
                 "Short user-facing goal for the current task (for set_plan)."}}},
           {"plan",
            nlohmann::json{
                {"type", "array"},
                {"minItems", 1},
                {"maxItems", 20},
                {"description", "Full ordered plan of 1-20 steps (for set_plan)."},
                {"items",
                 nlohmann::json{
                     {"type", "object"},
                     {"properties",
                      nlohmann::json{
                          {"id",
                           nlohmann::json{
                               {"type", "string"},
                               {"description",
                                "Stable step id. Auto-assigned when omitted."}}},
                          {"title",
                           nlohmann::json{
                               {"type", "string"},
                               {"description", "Short user-facing step title."}}},
                          {"status",
                           nlohmann::json{
                               {"type", "string"},
                               {"enum", nlohmann::json::array(
                                            {"pending", "in_progress", "done",
                                             "blocked"})}}},
                          {"reason",
                           nlohmann::json{
                               {"type", "string"},
                               {"description",
                                "Optional short reason, e.g. why blocked."}}}}},
                     {"required", nlohmann::json::array({"title", "status"})},
                     {"additionalProperties", false}}}}},
           {"stepId",
            nlohmann::json{
                {"type", "string"},
                {"description", "Step id to update (for update_step)."}}},
           {"status",
            nlohmann::json{
                {"type", "string"},
                {"enum",
                 nlohmann::json::array(
                     {"pending", "in_progress", "done", "blocked"})},
                {"description", "New step status (for update_step)."}}},
           {"reason",
            nlohmann::json{
                {"type", "string"},
                {"description",
                 "Optional short user-facing reason or progress note."}}},
       }},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
}

bool path_in_any(const std::filesystem::path& candidate,
                 const std::vector<std::filesystem::path>& dirs) {
  for (const auto& dir : dirs) {
    if (dir.empty()) continue;
    const std::filesystem::path normalized =
        platform::canonicalize_for_security(dir);
    if (path_within(normalized, candidate)) {
      return true;
    }
  }
  return false;
}

bool is_path_allowed(const std::filesystem::path& workspace,
                     const std::filesystem::path& candidate,
                     const ToolContext& context, bool is_write,
                     const std::filesystem::path& extra_dir = {}) {
  if (!extra_dir.empty()) {
    const std::filesystem::path normalized =
        platform::canonicalize_for_security(extra_dir);
    if (path_within(normalized, candidate)) {
      return true;
    }
  }
  if (!is_write && path_in_any(candidate, context.allowed_write_dirs)) {
    return true;
  }
  const auto& specific_dirs =
      is_write ? context.allowed_write_dirs : context.allowed_read_dirs;
  if (!specific_dirs.empty()) {
    return path_in_any(candidate, specific_dirs);
  }
  if (path_within(workspace, candidate)) {
    return true;
  }
  return path_in_any(candidate, context.allowed_dirs);
}

bool resolve_workspace_path(const ToolContext& context,
                              const std::string& path_text,
                              const char* tool_name,
                              std::filesystem::path* out_workspace,
                              std::filesystem::path* out_candidate,
                              ToolResult* out_error,
                              const std::filesystem::path& extra_dir = {}) {
  std::filesystem::path workspace = context.workspace;
  if (workspace.empty()) {
    workspace = std::filesystem::current_path();
  }
  workspace = platform::canonicalize_for_security(workspace);

  std::filesystem::path candidate = platform::path_from_utf8(path_text);
  if (candidate.is_relative()) {
    candidate = workspace / candidate;
  }
  candidate = platform::canonicalize_for_security(candidate);

  // The private secrets folder is always denied. Checked before the regular
  // permission tree and before approve_outside_path so nothing can grant it.
  if (platform::path_is_in_private_dir(candidate)) {
    *out_error = ToolResult::failure(
        std::string(tool_name) + " path is in the private secrets folder: " +
            path_text,
        "permission_denied");
    return false;
  }

  if (path_in_any(candidate, context.denied_dirs)) {
    *out_error = ToolResult::failure(
        std::string(tool_name) + " path is blocked by folder permissions: " +
            path_text,
        "permission_denied");
    return false;
  }

  const bool is_write =
      std::string_view(tool_name) == "write" ||
      std::string_view(tool_name) == "edit";
  bool allowed =
      is_path_allowed(workspace, candidate, context, is_write, extra_dir);
  if (!allowed && context.approve_outside_path) {
    allowed = context.approve_outside_path(
        tool_name, candidate,
        std::string(tool_name) + " requested access outside allowed folders: " +
            path_text);
  }
  if (!allowed) {
    *out_error = ToolResult::failure(
        std::string(tool_name) + " path escapes the workspace boundary: " +
            path_text,
        "out_of_workspace");
    return false;
  }
  *out_workspace = std::move(workspace);
  *out_candidate = std::move(candidate);
  return true;
}

std::string clip_process_output(std::string text, std::size_t max_bytes = 16384) {
  if (text.size() <= max_bytes) {
    return text;
  }
  return exec::truncate_utf8_head(text, max_bytes) + "\n... [truncated]";
}

ToolResult write_tool(const nlohmann::json& arguments,
                      const ToolContext& context) {
  const std::string path_text = read_json_string(arguments, "path");
  if (path_text.empty()) {
    return ToolResult::failure("write requires a non-empty 'path'",
                               "invalid_arguments");
  }
  if (!has_json_value(arguments, "content") ||
      !arguments.at("content").is_string()) {
    return ToolResult::failure("write requires a string 'content'",
                               "invalid_arguments");
  }
  const std::string content = arguments.at("content").get<std::string>();

  std::filesystem::path workspace;
  std::filesystem::path candidate;
  ToolResult path_err;
  if (!resolve_workspace_path(context, path_text, "write", &workspace,
                              &candidate, &path_err)) {
    return path_err;
  }

  std::error_code dir_err;
  if (candidate.has_parent_path()) {
    std::filesystem::create_directories(candidate.parent_path(), dir_err);
  }
  std::ofstream out(candidate, std::ios::binary | std::ios::trunc);
  if (!out) {
    return ToolResult::failure("failed to open file for writing: " + path_text,
                               "io_error");
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.close();
  if (!out) {
    return ToolResult::failure("failed while writing file: " + path_text,
                               "io_error");
  }
  return ToolResult::success("wrote " + std::to_string(content.size()) +
                             " bytes to " +
                             relative_or_absolute(workspace, candidate));
}

ToolResult edit_tool(const nlohmann::json& arguments,
                     const ToolContext& context) {
  const std::string path_text = read_json_string(arguments, "path");
  if (path_text.empty()) {
    return ToolResult::failure("edit requires a non-empty 'path'",
                               "invalid_arguments");
  }
  if (!has_json_value(arguments, "oldText") ||
      !arguments.at("oldText").is_string() ||
      !has_json_value(arguments, "newText") ||
      !arguments.at("newText").is_string()) {
    return ToolResult::failure("edit requires string 'oldText' and 'newText'",
                               "invalid_arguments");
  }
  const std::string old_text = arguments.at("oldText").get<std::string>();
  const std::string new_text = arguments.at("newText").get<std::string>();
  if (old_text.empty()) {
    return ToolResult::failure("edit requires a non-empty 'oldText'",
                               "invalid_arguments");
  }

  std::filesystem::path workspace;
  std::filesystem::path candidate;
  ToolResult path_err;
  if (!resolve_workspace_path(context, path_text, "edit", &workspace,
                              &candidate, &path_err)) {
    return path_err;
  }

  std::ifstream in(candidate, std::ios::binary);
  if (!in) {
    return ToolResult::failure("file not found: " + path_text,
                               "file_not_found");
  }
  std::ostringstream buf;
  buf << in.rdbuf();
  std::string content = buf.str();

  const std::size_t first = content.find(old_text);
  if (first == std::string::npos) {
    return ToolResult::failure("oldText not found in " + path_text,
                               "not_found");
  }
  if (content.find(old_text, first + old_text.size()) != std::string::npos) {
    return ToolResult::failure(
        "oldText matched multiple locations in " + path_text +
            "; provide more surrounding context",
        "ambiguous_match");
  }

  content.replace(first, old_text.size(), new_text);
  std::ofstream out(candidate, std::ios::binary | std::ios::trunc);
  if (!out) {
    return ToolResult::failure("failed to open file for writing: " + path_text,
                               "io_error");
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.close();
  if (!out) {
    return ToolResult::failure("failed while writing edited file: " + path_text,
                               "io_error");
  }
  return ToolResult::success("edited " +
                             relative_or_absolute(workspace, candidate));
}

ToolResult bash_tool(const nlohmann::json& arguments,
                     const ToolContext& context) {
  const std::string command = read_json_string(arguments, "command");
  if (command.empty()) {
    return ToolResult::failure("bash requires a non-empty 'command'",
                               "invalid_arguments");
  }
  // Best-effort: refuse commands that spell out the private secrets folder.
  if (platform::text_mentions_private_dir(command)) {
    return ToolResult::failure(
        "bash command mentions the private secrets folder",
        "permission_denied");
  }

  std::filesystem::path workspace = context.workspace;
  if (workspace.empty()) {
    workspace = std::filesystem::current_path();
  }
  std::error_code code;
  workspace = std::filesystem::absolute(workspace, code);

  std::filesystem::path workdir = workspace;
  const std::string workdir_arg = read_json_string(arguments, "workdir");
  if (!workdir_arg.empty()) {
    ToolResult path_err;
    if (!resolve_workspace_path(context, workdir_arg, "bash", &workspace,
                                &workdir, &path_err)) {
      return path_err;
    }
  }

  const int timeout_ms = static_cast<int>(std::clamp<std::int64_t>(
      read_json_int(arguments, "timeout_ms").value_or(30000), 1000, 300000));

  auto runner = exec::make_process_runner();
  if (!runner) {
    return ToolResult::failure("process runner unavailable", "unavailable");
  }

  exec::ProcessRequest req;
#if defined(_WIN32)
  const std::filesystem::path ps = exec::find_powershell();
  const std::string ps_command =
      "[Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "
      "$OutputEncoding = [System.Text.Encoding]::UTF8; " +
      command;
  req.argv = {ps.empty() ? std::string("powershell.exe")
                         : platform::path_to_utf8(ps),
              "-NoProfile", "-NonInteractive", "-Command", ps_command};
#else
  req.argv = {"/bin/sh", "-c", command};
#endif
  req.working_directory = workdir;
  req.timeout_ms = timeout_ms;
  req.create_no_window = true;

  const exec::ProcessResult res = runner->run(req);
  std::string combined = exec::ensure_valid_utf8(res.std_out);
  if (!res.std_err.empty()) {
    if (!combined.empty() && combined.back() != '\n') {
      combined.push_back('\n');
    }
    combined += "--- stderr ---\n" + exec::ensure_valid_utf8(res.std_err);
  }

  std::filesystem::path full_log_path;
  if (!context.data_dir.empty() && !combined.empty()) {
    exec::ExecutionLogStore log_store(context.data_dir);
    full_log_path = log_store.save("bash", combined);
  }

  exec::ProjectionOptions projection;
  projection.max_bytes = 8192;
  projection.head_lines = 20;
  projection.tail_lines = 80;
  projection.full_log_path = full_log_path;
  const exec::ProjectedOutput projected =
      exec::project_output(combined, projection);

  std::ostringstream out;
  out << "exit_code: " << res.exit_code << "\n";
  if (!projected.text.empty()) {
    out << projected.text << "\n";
  }
  if (res.timed_out()) {
    return ToolResult::failure(out.str() + "command timed out", "timeout");
  }
  if (!res.spawned()) {
    return ToolResult::failure(
        res.error.empty() ? "failed to spawn shell" : res.error,
        "spawn_failed");
  }
  if (res.exit_code != 0) {
    return ToolResult::failure(out.str(), "command_failed");
  }
  return ToolResult::success(out.str());
}

ToolResult progress_tool(const nlohmann::json& arguments) {
  if (!arguments.is_object()) {
    return ToolResult::failure("progress arguments must be an object",
                               "invalid_arguments");
  }
  const std::string action =
      trim_whitespace(read_json_string(arguments, "action"));
  if (action.empty()) {
    return ToolResult::failure(
        "progress requires action='set_plan' or 'update_step'",
        "invalid_arguments");
  }
  const auto read_optional_string =
      [&](const char* key, bool* valid) -> std::string {
    *valid = true;
    if (!has_json_value(arguments, key)) {
      return {};
    }
    if (!arguments.at(key).is_string()) {
      *valid = false;
      return {};
    }
    return trim_whitespace(arguments.at(key).get<std::string>());
  };

  if (action == "set_plan") {
    const bool has_intent = has_json_value(arguments, "intent");
    const bool has_plan = has_json_value(arguments, "plan");
    if (!has_intent && !has_plan) {
      return ToolResult::failure(
          "progress set_plan requires 'intent' or 'plan'",
          "invalid_arguments");
    }
    nlohmann::json normalized = {{"ok", true}, {"action", "set_plan"}};
    if (has_intent) {
      bool valid = true;
      const std::string intent = read_optional_string("intent", &valid);
      if (!valid || intent.empty()) {
        return ToolResult::failure(
            "progress 'intent' must be a non-empty string",
            "invalid_arguments");
      }
      normalized["intent"] = intent;
    }
    if (has_plan) {
      const auto& raw_plan = arguments.at("plan");
      if (!raw_plan.is_array() || raw_plan.empty() || raw_plan.size() > 20) {
        return ToolResult::failure(
            "progress 'plan' must be an array of 1 to 20 steps",
            "invalid_arguments");
      }
      nlohmann::json plan = nlohmann::json::array();
      std::set<std::string> ids;
      for (std::size_t index = 0; index < raw_plan.size(); ++index) {
        const auto& item = raw_plan.at(index);
        if (!item.is_object()) {
          return ToolResult::failure(
              "each progress plan step must be an object",
              "invalid_arguments");
        }
        const auto read_step_string = [&](const char* key) -> std::string {
          if (!item.contains(key) || !item.at(key).is_string()) {
            return {};
          }
          return trim_whitespace(item.at(key).get<std::string>());
        };
        const std::string title = read_step_string("title");
        if (title.empty()) {
          return ToolResult::failure(
              "each progress plan step requires a non-empty 'title'",
              "invalid_arguments");
        }
        const std::string status = read_step_string("status");
        if (!valid_progress_status(status)) {
          return ToolResult::failure(
              "progress step 'status' must be pending, in_progress, done or "
              "blocked",
              "invalid_arguments");
        }
        std::string id;
        if (item.contains("id") && !item.at("id").is_null()) {
          if (!item.at("id").is_string()) {
            return ToolResult::failure(
                "progress step 'id' must be a string",
                "invalid_arguments");
          }
          id = trim_whitespace(item.at("id").get<std::string>());
        }
        if (id.empty()) {
          id = std::to_string(index + 1);
        }
        if (!ids.insert(id).second) {
          return ToolResult::failure(
              "progress plan step ids must be unique: " + id,
              "invalid_arguments");
        }
        nlohmann::json step = {{"id", id}, {"title", title}, {"status", status}};
        if (item.contains("reason") && !item.at("reason").is_null()) {
          if (!item.at("reason").is_string()) {
            return ToolResult::failure(
                "progress step 'reason' must be a string",
                "invalid_arguments");
          }
          const std::string reason =
              trim_whitespace(item.at("reason").get<std::string>());
          if (!reason.empty()) {
            step["reason"] = reason;
          }
        }
        plan.push_back(std::move(step));
      }
      normalized["plan"] = std::move(plan);
    }
    bool valid = true;
    const std::string reason = read_optional_string("reason", &valid);
    if (!valid) {
      return ToolResult::failure("progress 'reason' must be a string",
                                 "invalid_arguments");
    }
    if (!reason.empty()) {
      normalized["reason"] = reason;
    }
    return ToolResult::success(normalized.dump());
  }

  if (action == "update_step") {
    bool valid = true;
    const std::string step_id = read_optional_string("stepId", &valid);
    if (!valid || step_id.empty()) {
      return ToolResult::failure(
          "progress update_step requires a non-empty 'stepId'",
          "invalid_arguments");
    }
    const std::string status = read_optional_string("status", &valid);
    if (!valid || !valid_progress_status(status)) {
      return ToolResult::failure(
          "progress update_step 'status' must be pending, in_progress, done "
          "or blocked",
          "invalid_arguments");
    }
    nlohmann::json normalized = {{"ok", true},
                                 {"action", "update_step"},
                                 {"stepId", step_id},
                                 {"status", status}};
    const std::string reason = read_optional_string("reason", &valid);
    if (!valid) {
      return ToolResult::failure("progress 'reason' must be a string",
                                 "invalid_arguments");
    }
    if (!reason.empty()) {
      normalized["reason"] = reason;
    }
    return ToolResult::success(normalized.dump());
  }

  return ToolResult::failure(
      "unknown progress action: " + action +
          " (expected 'set_plan' or 'update_step')",
      "invalid_arguments");
}

}  // namespace

ToolResult read_tool(const nlohmann::json& arguments,
                     const ToolContext& context,
                     const BuiltinToolOptions& options) {
  const std::string path_text = read_json_string(arguments, "path");
  if (path_text.empty()) {
    return ToolResult::failure("read requires a non-empty 'path'",
                               "invalid_arguments");
  }

  std::filesystem::path workspace;
  std::filesystem::path candidate;
  ToolResult path_err;
  if (!resolve_workspace_path(context, path_text, "read", &workspace,
                              &candidate, &path_err, options.skills_dir)) {
    return path_err;
  }

  std::ifstream stream(candidate, std::ios::binary);
  if (!stream) {
    return ToolResult::failure("file not found: " + path_text,
                               "file_not_found");
  }

  std::ostringstream buffer;
  buffer << stream.rdbuf();
  const std::string raw = exec::ensure_valid_utf8(buffer.str());
  if (raw.find('\0') != std::string::npos) {
    return ToolResult::failure("refusing to read binary file: " + path_text,
                               "binary_file");
  }

  const std::vector<std::string> lines = split_lines(raw);
  const std::int64_t total = static_cast<std::int64_t>(lines.size());
  if (total == 0) {
    return ToolResult::success(relative_or_absolute(workspace, candidate) +
                               " is empty\n");
  }

  std::int64_t start = read_json_int(arguments, "start_line").value_or(1);
  std::int64_t end =
      read_json_int(arguments, "end_line").value_or(start + 1);
  if (start < 1) {
    return ToolResult::failure("start_line must be >= 1", "invalid_arguments");
  }
  if (end < start) {
    return ToolResult::failure("end_line must be >= start_line",
                               "invalid_arguments");
  }

  const std::int64_t max_lines =
      static_cast<std::int64_t>(std::max<std::size_t>(1, options.read_max_lines));
  bool clamped = false;
  if (end - start + 1 > max_lines) {
    end = start + max_lines - 1;
    clamped = true;
  }
  if (start > total) {
    return ToolResult::success(
        relative_or_absolute(workspace, candidate) + " has " +
        std::to_string(total) + " lines; requested start_line " +
        std::to_string(start) + " is past the end\n");
  }
  end = std::min(end, total);

  std::ostringstream out;
  out << relative_or_absolute(workspace, candidate) << " lines " << start << "-"
      << end << " of " << total << "\n";
  for (std::int64_t line = start; line <= end; ++line) {
    out << line << ": " << lines[static_cast<std::size_t>(line - 1)] << "\n";
  }
  if (clamped || end < total) {
    out << "... (line range limited to " << max_lines
        << " lines; use start_line/end_line to continue)\n";
  }
  return ToolResult::success(out.str());
}

ToolResult skill_load_tool(const nlohmann::json& arguments,
                           const ToolContext& context,
                           const BuiltinToolOptions& options) {
  (void)context;
  const std::string name = read_json_string(arguments, "name");
  if (name.empty()) {
    return ToolResult::failure("skill_load requires a non-empty 'name'",
                               "invalid_arguments");
  }
  if (name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos || name.find("..") != std::string::npos) {
    return ToolResult::failure("invalid skill name: " + name,
                               "invalid_arguments");
  }

  const std::filesystem::path directory = options.skills_dir;
  if (directory.empty()) {
    return ToolResult::failure("skills directory is not configured",
                               "skill_not_found");
  }

  const std::vector<std::filesystem::path> candidates = {
      directory / (name + ".md"),
      directory / name / "SKILL.md",
      directory / name / "skill.md",
  };
  for (const auto& candidate : candidates) {
    std::error_code code;
    if (!std::filesystem::is_regular_file(candidate, code)) {
      continue;
    }
    std::ifstream stream(candidate, std::ios::binary);
    if (!stream) {
      continue;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return ToolResult::success(buffer.str());
  }

  std::ostringstream out;
  out << "skill not found: " << name << "\n";
  const auto entries = scan_skills(directory);
  if (!entries.empty()) {
    out << "available skills:\n" << format_skill_index(entries);
  }
  return ToolResult::failure(out.str(), "skill_not_found");
}

std::vector<SkillIndexEntry> scan_skills(
    const std::filesystem::path& directory) {
  std::vector<SkillIndexEntry> entries;
  std::error_code code;
  if (directory.empty() || !std::filesystem::is_directory(directory, code)) {
    return entries;
  }

  for (const auto& item : std::filesystem::directory_iterator(directory, code)) {
    if (code) {
      break;
    }
    const bool is_regular = item.is_regular_file(code);
    if (is_regular && item.path().extension() == ".md") {
      SkillIndexEntry entry;
      entry.name = platform::path_to_utf8(item.path().stem());
      entry.description = first_description_line(read_prefix(item.path()));
      entry.path = item.path();
      if (!entry.name.empty()) {
        entries.push_back(std::move(entry));
      }
      continue;
    }
    if (item.is_directory(code)) {
      const std::filesystem::path skill_file = item.path() / "SKILL.md";
      const std::filesystem::path lower_file = item.path() / "skill.md";
      std::filesystem::path chosen;
      if (std::filesystem::is_regular_file(skill_file, code)) {
        chosen = skill_file;
      } else if (std::filesystem::is_regular_file(lower_file, code)) {
        chosen = lower_file;
      }
      if (!chosen.empty()) {
        SkillIndexEntry entry;
        entry.name = platform::path_to_utf8(item.path().filename());
        entry.description = first_description_line(read_prefix(chosen));
        entry.path = chosen;
        entries.push_back(std::move(entry));
      }
    }
  }

  std::sort(entries.begin(), entries.end(),
            [](const SkillIndexEntry& left, const SkillIndexEntry& right) {
              return left.name < right.name;
            });
  return entries;
}

std::string format_skill_index(const std::vector<SkillIndexEntry>& entries) {
  std::ostringstream out;
  for (const auto& entry : entries) {
    out << "- " << entry.name;
    if (!entry.description.empty()) {
      out << ": " << entry.description;
    }
    out << "\n";
  }
  return out.str();
}

std::vector<std::string> skill_index_lines(
    const std::vector<SkillIndexEntry>& entries) {
  std::vector<std::string> lines;
  lines.reserve(entries.size());
  for (const auto& entry : entries) {
    std::string line = entry.name;
    if (!entry.path.empty()) {
      line += " (" + platform::path_to_utf8(entry.path) + ")";
    }
    if (!entry.description.empty()) {
      line += ": " + entry.description;
    }
    lines.push_back(std::move(line));
  }
  return lines;
}

std::vector<ToolDefinition> make_builtin_tools(
    const BuiltinToolOptions& options) {
  std::vector<ToolDefinition> tools;

  ToolDefinition read;
  read.name = "read";
  read.description =
      "Read a text file inside the workspace using an explicit line range. "
      "The number of returned lines is capped; use start_line/end_line to page.";
  read.parameters = read_parameters();
  read.handler = [options](const nlohmann::json& arguments,
                           const ToolContext& context) {
    return read_tool(arguments, context, options);
  };
  tools.push_back(std::move(read));

  ToolDefinition bash;
  bash.name = "bash";
  bash.description =
      "Execute a shell command inside the workspace and return exit code, "
      "stdout, and stderr.";
  bash.parameters = bash_parameters();
  bash.handler = [](const nlohmann::json& arguments,
                    const ToolContext& context) {
    return bash_tool(arguments, context);
  };
  tools.push_back(std::move(bash));

  ToolDefinition edit;
  edit.name = "edit";
  edit.description =
      "Edit a file inside the workspace by replacing an exact unique oldText "
      "occurrence with newText.";
  edit.parameters = edit_parameters();
  edit.handler = [](const nlohmann::json& arguments,
                    const ToolContext& context) {
    return edit_tool(arguments, context);
  };
  tools.push_back(std::move(edit));

  ToolDefinition write;
  write.name = "write";
  write.description =
      "Write or overwrite a text file inside the workspace (creates parent "
      "directories if needed).";
  write.parameters = write_parameters();
  write.handler = [](const nlohmann::json& arguments,
                     const ToolContext& context) {
    return write_tool(arguments, context);
  };
  tools.push_back(std::move(write));

  ToolDefinition progress;
  progress.name = "progress";
  progress.description =
      "Report a short user-facing intent and step-by-step progress plan so "
      "the UI can show what you are doing and why. Use action='set_plan' at "
      "the start of a task and whenever the plan or intent changes; use "
      "action='update_step' when a step starts, finishes or becomes blocked. "
      "Keep intent/reasons concise and do not include hidden chain-of-thought.";
  progress.parameters = progress_parameters();
  progress.handler = [](const nlohmann::json& arguments,
                        const ToolContext&) {
    return progress_tool(arguments);
  };
  tools.push_back(std::move(progress));

  return tools;
}

void register_builtin_tools(ToolRegistry& registry,
                            const BuiltinToolOptions& options) {
  for (auto& tool : make_builtin_tools(options)) {
    registry.add(std::move(tool));
  }
}

}  // namespace kantoku::tools
