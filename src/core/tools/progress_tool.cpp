#include "core/tools/builtin_tools.h"

#include <set>
#include <string>
#include <utility>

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

}  // namespace

nlohmann::json progress_parameters() {
  nlohmann::json step_status_enum =
      nlohmann::json::array({"pending", "in_progress", "done", "blocked"});
  nlohmann::json step_properties = nlohmann::json::object();
  step_properties["id"] = {
      {"type", "string"},
      {"description", "Stable step id. Auto-assigned when omitted."}};
  step_properties["title"] = {
      {"type", "string"},
      {"description", "Short user-facing step title."}};
  step_properties["status"] = {
      {"type", "string"},
      {"enum", step_status_enum}};
  step_properties["reason"] = {
      {"type", "string"},
      {"description", "Optional short reason, e.g. why blocked."}};
  nlohmann::json plan_items = nlohmann::json::object();
  plan_items["type"] = "object";
  plan_items["properties"] = std::move(step_properties);
  plan_items["required"] = nlohmann::json::array({"title", "status"});
  plan_items["additionalProperties"] = false;

  nlohmann::json properties = nlohmann::json::object();
  properties["action"] = {
      {"type", "string"},
      {"enum", nlohmann::json::array({"set_plan", "update_step"})},
      {"description",
       "set_plan declares intent and/or a full plan; update_step marks one "
       "existing step."}};
  properties["intent"] = {
      {"type", "string"},
      {"description",
       "Short user-facing goal for the current task (for set_plan)."}};
  nlohmann::json plan = nlohmann::json::object();
  plan["type"] = "array";
  plan["minItems"] = 1;
  plan["maxItems"] = 20;
  plan["description"] = "Full ordered plan of 1-20 steps (for set_plan).";
  plan["items"] = std::move(plan_items);
  properties["plan"] = std::move(plan);
  properties["stepId"] = {
      {"type", "string"},
      {"description", "Step id to update (for update_step)."}};
  properties["status"] = {
      {"type", "string"},
      {"enum", std::move(step_status_enum)},
      {"description", "New step status (for update_step)."}};
  properties["reason"] = {
      {"type", "string"},
      {"description", "Optional short user-facing reason or progress note."}};

  nlohmann::json parameters = nlohmann::json::object();
  parameters["type"] = "object";
  parameters["properties"] = std::move(properties);
  parameters["required"] = nlohmann::json::array({"action"});
  parameters["additionalProperties"] = false;
  return parameters;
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

}  // namespace kantoku::tools
