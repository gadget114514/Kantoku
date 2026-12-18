#include "core/tools/session_tools.h"

#include <string>
#include <utility>
#include <vector>

namespace kantoku::tools {
namespace {

std::string string_field(const nlohmann::json& value, const char* key,
                         const std::string& fallback = {}) {
  if (!value.is_object() || !value.contains(key) || !value.at(key).is_string()) {
    return fallback;
  }
  return value.at(key).get<std::string>();
}

std::vector<std::string> string_list_field(const nlohmann::json& value,
                                           const char* key,
                                           const char* child) {
  std::vector<std::string> items;
  if (!value.is_object() || !value.contains(key) ||
      !value.at(key).is_object() || !value.at(key).contains(child) ||
      !value.at(key).at(child).is_array()) {
    return items;
  }
  for (const auto& item : value.at(key).at(child)) {
    if (item.is_string()) {
      items.push_back(item.get<std::string>());
    }
  }
  return items;
}

ToolResult publish_action(const nlohmann::json& arguments,
                          const ToolContext& context,
                          const SessionToolDeps& deps) {
  if (!deps.handle) {
    return ToolResult::failure(
        "session publish is not available in this host",
        "unavailable",
        {"publish from a session that has the session graph enabled"});
  }
  if (!arguments.is_object()) {
    return ToolResult::failure("session expects an object",
                               "invalid_arguments");
  }

  nlohmann::json output;
  if (arguments.contains("output")) {
    if (!arguments.at("output").is_object()) {
      return ToolResult::failure(
          "session publish 'output' must be an object", "invalid_arguments",
          {"use summary/decisions/artifacts/openIssues or output.ports"});
    }
    output = arguments.at("output");
  } else {
    output = nlohmann::json::object();
    for (const char* key :
         {"summary", "decisions", "artifacts", "openIssues"}) {
      if (arguments.contains(key)) {
        output[key] = arguments.at(key);
      }
    }
  }
  if (!output.is_object() || output.empty()) {
    return ToolResult::failure(
        "session publish requires a 'summary' (or a non-empty 'output' object)",
        "invalid_arguments",
        {"include summary, decisions, artifacts and openIssues"});
  }
  if (arguments.contains("attachments")) {
    if (!arguments.at("attachments").is_array()) {
      return ToolResult::failure(
          "session publish 'attachments' must be an array of file paths",
          "invalid_arguments");
    }
    output["attachments"] = arguments.at("attachments");
  }

  nlohmann::json params = {{"output", output}};
  std::string session_id = string_field(arguments, "sessionId");
  if (session_id.empty()) {
    session_id = context.session_id;
  }
  if (!session_id.empty()) {
    params["sessionId"] = session_id;
  }
  const std::string rationale = string_field(arguments, "rationale");
  if (!rationale.empty()) {
    params["rationale"] = rationale;
  }

  try {
    const nlohmann::json result = deps.handle("publish_output", params);
    if (result.is_object() && result.value("ok", false)) {
      ToolResult success = ToolResult::success(result.dump(2));
      success.refresh_session =
          !context.session_id.empty() && session_id == context.session_id;
      return success;
    }
    const std::string error =
        string_field(result, "error", "session publish failed");
    const std::string error_class =
        string_field(result, "errorClass", "publish_failed");
    return ToolResult::failure(
        error, error_class,
        string_list_field(result, "data", "nextActions"));
  } catch (const std::exception& error) {
    return ToolResult::failure(
        std::string("session publish failed: ") + error.what(),
        "publish_failed");
  }
}

ToolResult run_session_action(const nlohmann::json& arguments,
                              const ToolContext& context,
                              const SessionToolDeps& deps) {
  if (!arguments.is_object()) {
    return ToolResult::failure("session expects an object",
                               "invalid_arguments");
  }
  const std::string action = string_field(arguments, "action");
  if (action.empty()) {
    return ToolResult::failure(
        "session requires 'action'", "invalid_arguments",
        {"use action='publish' to publish a summary"});
  }
  if (action == "publish") {
    return publish_action(arguments, context, deps);
  }
  return ToolResult::failure(
      "unknown session action: " + action, "invalid_arguments",
      {"supported actions: publish"});
}

}  // namespace

std::vector<ToolDefinition> make_session_tools(SessionToolDeps deps) {
  std::vector<ToolDefinition> tools;

  ToolDefinition session;
  session.name = "session";
  session.description =
      "Operate on Kantoku sessions through the session graph. "
      "action='publish' publishes this session's structured output: the "
      "manager validates ports, increments the output version, delivers the "
      "value to connected sessions, and wakes a receiver when its required "
      "inputs are satisfied. decisions is an array of {key, rationale} "
      "objects; openIssues is a string (use newlines for multiple items); "
      "attachments is an array of file paths passed to connected sessions. "
      "Provide summary/decisions/artifacts/openIssues, or an explicit output "
      "object (including custom output.ports).";
  session.parameters = {
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", nlohmann::json::array({"publish"})},
          {"description", "Session operation to run."}}},
        {"sessionId",
         {{"type", "string"},
          {"description",
           "Session to publish. Defaults to the calling session."}}},
        {"summary",
         {{"type", "string"},
          {"description",
           "One-paragraph conclusion. Required unless 'output' is given."}}},
        {"decisions",
         {{"type", "array"},
          {"description",
           "Decisions as objects. Use key + rationale; string arrays are "
           "rejected by the decisions port."},
          {"items",
           {{"type", "object"},
            {"properties",
             {{"key", {{"type", "string"}}},
              {"rationale", {{"type", "string"}}}}},
            {"required", nlohmann::json::array({"key", "rationale"})}}}}},
        {"artifacts", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"attachments",
         {{"type", "array"},
          {"items", {{"type", "string"}}},
          {"description",
           "File paths to pass to connected sessions. They are delivered as "
           "paths (not file contents); the receiver needs read access."}}},
        {"openIssues",
         {{"type", "string"},
          {"description",
           "Builtin out.openIssues is a text port. Use a string; separate "
           "multiple issues with newlines."}}},
        {"output",
         {{"type", "object"},
          {"description",
           "Advanced form: the full output object, e.g. {\"summary\": ..., "
           "\"ports\": {\"summary\": ...}}."}}},
        {"rationale", {{"type", "string"}}}}},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
  session.side_effects = true;
  // Publishing session output/ports stays available in plan mode so plans
  // can publish their results; readonly mode still removes the tool.
  session.allow_in_plan = true;
  SessionToolDeps handler_deps = std::move(deps);
  session.handler = [handler_deps = std::move(handler_deps)](
                        const nlohmann::json& arguments,
                        const ToolContext& context) {
    return run_session_action(arguments, context, handler_deps);
  };
  tools.push_back(std::move(session));

  return tools;
}

void register_session_tools(ToolRegistry& registry, SessionToolDeps deps) {
  for (auto& tool : make_session_tools(std::move(deps))) {
    registry.add(std::move(tool));
  }
}

}  // namespace kantoku::tools
