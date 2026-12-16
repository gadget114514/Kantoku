#include "core/supervisor/action_protocol.h"

#include <algorithm>
#include <sstream>

namespace kantoku::supervisor {
namespace {

bool contains(const std::vector<std::string>& values,
              const std::string& needle) {
  return std::find(values.begin(), values.end(), needle) != values.end();
}

bool has_string(const nlohmann::json& arguments, const char* key,
                bool require_non_empty = true) {
  if (!arguments.is_object() || !arguments.contains(key) ||
      !arguments.at(key).is_string()) {
    return false;
  }
  return !require_non_empty || !arguments.at(key).get<std::string>().empty();
}

std::optional<ProtocolViolation> validate_arguments(
    const std::string& tool, const nlohmann::json& arguments,
    const ProtocolSchema& schema) {
  if (tool == "exec") {
    if (!has_string(arguments, "command")) {
      return ProtocolViolation{ViolationCode::MissingArgument,
                               "exec requires a non-empty string 'command'"};
    }
    if (arguments.contains("timeout_ms") &&
        !arguments.at("timeout_ms").is_number()) {
      return ProtocolViolation{ViolationCode::InvalidArgumentType,
                               "exec 'timeout_ms' must be a number"};
    }
    return std::nullopt;
  }
  if (tool == "task_manage") {
    if (!has_string(arguments, "action")) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "task_manage requires a non-empty string 'action'"};
    }
    return std::nullopt;
  }
  if (tool == "dispatch") {
    const auto it = arguments.find("taskIds");
    const bool has_tasks =
        it != arguments.end() && it->is_array() && !it->empty();
    if (schema.work_dispatch) {
      if (!has_tasks && !has_string(arguments, "goal") &&
          !has_string(arguments, "title")) {
        return ProtocolViolation{
            ViolationCode::MissingArgument,
            "dispatch requires taskIds, or a non-empty 'goal' or 'title'"};
      }
    } else if (!has_tasks) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "dispatch requires a non-empty 'taskIds' array"};
    }
    if (has_tasks) {
      for (const auto& value : *it) {
        if (!value.is_string() || value.get<std::string>().empty()) {
          return ProtocolViolation{
              ViolationCode::InvalidArgumentType,
              "dispatch 'taskIds' must contain task id strings"};
        }
      }
    }
    return std::nullopt;
  }
  if (tool == "resolve") {
    if (!has_string(arguments, "escalationId") ||
        !has_string(arguments, "answer") || !has_string(arguments, "rationale")) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "resolve requires 'escalationId', 'answer' and 'rationale'"};
    }
    return std::nullopt;
  }
  if (tool == "read") {
    if (!has_string(arguments, "path")) {
      return ProtocolViolation{ViolationCode::MissingArgument,
                               "read requires a non-empty string 'path'"};
    }
    return std::nullopt;
  }
  if (tool == "write") {
    if (!has_string(arguments, "path")) {
      return ProtocolViolation{ViolationCode::MissingArgument,
                               "write requires a non-empty string 'path'"};
    }
    if (!arguments.contains("content") ||
        !arguments.at("content").is_string()) {
      return ProtocolViolation{ViolationCode::MissingArgument,
                               "write requires a string 'content'"};
    }
    return std::nullopt;
  }
  if (tool == "edit") {
    if (!has_string(arguments, "path") ||
        !has_string(arguments, "oldText") ||
        !has_string(arguments, "newText")) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "edit requires 'path', 'oldText' and 'newText'"};
    }
    return std::nullopt;
  }
  if (tool == "wait") {
    if (!arguments.contains("timeout_sec") ||
        !arguments.at("timeout_sec").is_number()) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "wait requires a numeric 'timeout_sec'"};
    }
    return std::nullopt;
  }
  if (tool == "memory") {
    if (!has_string(arguments, "action")) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "memory requires a non-empty string 'action'"};
    }
    if (arguments.at("action").get<std::string>() != "query") {
      return ProtocolViolation{
          ViolationCode::InvalidArgumentType,
          "memory only supports action='query'"};
    }
    if (!has_string(arguments, "query")) {
      return ProtocolViolation{ViolationCode::MissingArgument,
                               "memory query requires a non-empty 'query'"};
    }
    return std::nullopt;
  }
  if (tool == "session_manage") {
    if (!has_string(arguments, "action")) {
      return ProtocolViolation{
          ViolationCode::MissingArgument,
          "session_manage requires a non-empty string 'action'"};
    }
    return std::nullopt;
  }
  return std::nullopt;
}

ProtocolParseResult from_tool_call(const llm::ToolCall& call,
                                   const ProtocolSchema& schema) {
  ProtocolParseResult result;
  if (contains(schema.forbidden_tools, call.name)) {
    result.violation = ProtocolViolation{
        ViolationCode::ForbiddenTool,
        "tool '" + call.name +
            "' is not available to the supervisor; delegate the work with dispatch"};
    return result;
  }
  if (!contains(schema.allowed_tools, call.name)) {
    result.violation = ProtocolViolation{
        ViolationCode::UnknownTool, "unknown supervisor tool: " + call.name};
    return result;
  }

  nlohmann::json arguments = nlohmann::json::object();
  if (!call.arguments.empty()) {
    try {
      arguments = nlohmann::json::parse(call.arguments);
    } catch (const std::exception& exception) {
      result.violation =
          ProtocolViolation{ViolationCode::InvalidArgumentsJson,
                            "tool arguments are not valid JSON: " +
                                std::string(exception.what())};
      return result;
    }
    if (!arguments.is_object()) {
      result.violation = ProtocolViolation{
          ViolationCode::ArgumentsNotObject,
          "tool arguments must be a JSON object: " + call.arguments};
      return result;
    }
  }

  if (const auto violation = validate_arguments(call.name, arguments, schema)) {
    result.violation = *violation;
    return result;
  }

  result.ok = true;
  result.action.tool_name = call.name;
  result.action.arguments = std::move(arguments);
  result.action.kind =
      call.name == schema.dispatch_tool ? ActionKind::Dispatch : ActionKind::Tool;
  return result;
}

// A model without native tool calling may emit a JSON action in text.
std::optional<llm::ToolCall> textual_action(const std::string& text) {
  const std::string trimmed = trim(text);
  if (trimmed.size() < 2 || trimmed.front() != '{' ||
      trimmed.back() != '}') {
    return std::nullopt;
  }
  nlohmann::json value;
  try {
    value = nlohmann::json::parse(trimmed);
  } catch (const std::exception&) {
    return std::nullopt;
  }
  if (!value.is_object()) {
    return std::nullopt;
  }
  llm::ToolCall call;
  if (value.contains("tool") && value.at("tool").is_string()) {
    call.name = value.at("tool").get<std::string>();
  } else if (value.contains("action") && value.at("action").is_string()) {
    call.name = value.at("action").get<std::string>();
  } else {
    return std::nullopt;
  }
  if (value.contains("arguments")) {
    call.arguments = value.at("arguments").is_string()
                         ? value.at("arguments").get<std::string>()
                         : value.at("arguments").dump();
  } else {
    nlohmann::json arguments = value;
    arguments.erase("tool");
    arguments.erase("action");
    call.arguments = arguments.dump();
  }
  return call;
}

}  // namespace

std::string_view violation_code_name(ViolationCode code) {
  switch (code) {
    case ViolationCode::None:
      return "none";
    case ViolationCode::EmptyResponse:
      return "empty_response";
    case ViolationCode::MultipleActions:
      return "multiple_actions";
    case ViolationCode::InvalidArgumentsJson:
      return "invalid_arguments_json";
    case ViolationCode::ArgumentsNotObject:
      return "arguments_not_object";
    case ViolationCode::UnknownTool:
      return "unknown_tool";
    case ViolationCode::ForbiddenTool:
      return "forbidden_tool";
    case ViolationCode::MissingArgument:
      return "missing_argument";
    case ViolationCode::InvalidArgumentType:
      return "invalid_argument_type";
  }
  return "unknown";
}

std::string ProtocolViolation::error_class() const {
  return "supervisor_protocol_violation";
}

ProtocolParseResult parse_supervisor_response(
    const SupervisorResponse& response, const ProtocolSchema& schema) {
  ProtocolParseResult result;

  const std::string text = trim(response.text);
  const auto text_action = textual_action(text);

  if (response.tool_calls.size() > 1) {
    result.violation = ProtocolViolation{
        ViolationCode::MultipleActions,
        "expected exactly one action per turn but received " +
            std::to_string(response.tool_calls.size()) + " tool calls"};
    return result;
  }

  if (response.tool_calls.size() == 1) {
    if (text_action.has_value()) {
      result.violation = ProtocolViolation{
          ViolationCode::MultipleActions,
          "both a tool call and a textual action were returned; return one action only"};
      return result;
    }
    return from_tool_call(response.tool_calls.front(), schema);
  }

  if (text.empty()) {
    result.violation = ProtocolViolation{
        ViolationCode::EmptyResponse,
        "the response contained neither text nor a tool call"};
    return result;
  }

  if (text_action.has_value()) {
    return from_tool_call(*text_action, schema);
  }

  result.ok = true;
  result.action.kind = ActionKind::Final;
  result.action.text = response.text;
  return result;
}

std::string correction_prompt(const ProtocolViolation& violation, int attempt) {
  std::ostringstream out;
  out << "[HARNESS] Protocol violation (" << violation_code_name(violation.code)
      << "): " << violation.detail << "\n"
      << "Return exactly ONE action this turn: a single tool call "
         "(exec / task_manage / dispatch / resolve / memory / "
         "session_manage), or a final text report with no tool call. "
         "Do not combine actions.\n";
  if (attempt > 0) {
    out << "This is correction attempt " << attempt
        << "; another violation will be escalated to the user.\n";
  }
  return out.str();
}

}  // namespace kantoku::supervisor
