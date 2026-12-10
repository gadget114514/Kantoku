#include "core/mcp/mcp_types.h"

#include <algorithm>
#include <utility>

#include "core/exec/projection.h"
#include "core/exec/text.h"

namespace kantoku::mcp {

std::int64_t clamp_timeout_ms(std::int64_t requested_ms) {
  if (requested_ms <= 0) {
    return kDefaultToolTimeoutMs;
  }
  return std::min(requested_ms, kMaxToolTimeoutMs);
}

std::string_view approval_decision_name(ApprovalDecision decision) {
  switch (decision) {
    case ApprovalDecision::Allow:
      return "allow";
    case ApprovalDecision::Confirm:
      return "confirm";
    case ApprovalDecision::Deny:
      return "deny";
  }
  return "confirm";
}

ApprovalDecision approval_decision_from_string(std::string_view value,
                                               ApprovalDecision fallback) {
  if (value == "allow" || value == "auto" || value == "approved") {
    return ApprovalDecision::Allow;
  }
  if (value == "confirm" || value == "ask" || value == "approval") {
    return ApprovalDecision::Confirm;
  }
  if (value == "deny" || value == "block" || value == "forbidden") {
    return ApprovalDecision::Deny;
  }
  return fallback;
}

std::string_view mcp_error_class_name(McpErrorClass error_class) {
  switch (error_class) {
    case McpErrorClass::None:
      return "none";
    case McpErrorClass::Config:
      return "config_error";
    case McpErrorClass::Transport:
      return "transport_error";
    case McpErrorClass::Timeout:
      return "timeout";
    case McpErrorClass::Cancelled:
      return "cancelled";
    case McpErrorClass::ApprovalRequired:
      return "approval_required";
    case McpErrorClass::ApprovalDenied:
      return "approval_denied";
    case McpErrorClass::Protocol:
      return "protocol_error";
    case McpErrorClass::Tool:
      return "tool_error";
    case McpErrorClass::Server:
      return "server_error";
  }
  return "mcp_error";
}

McpError McpError::make(McpErrorClass error_class, std::string summary,
                        std::vector<std::string> next_actions,
                        nlohmann::json details) {
  McpError error;
  error.error_class = error_class;
  error.summary = std::move(summary);
  error.next_actions = std::move(next_actions);
  if (!details.is_null()) {
    error.details = std::move(details);
  }
  return error;
}

nlohmann::json McpError::to_json() const {
  nlohmann::json value = {
      {"ok", false},
      {"error_class", std::string(mcp_error_class_name(error_class))},
      {"summary", summary},
  };
  if (!next_actions.empty()) {
    value["next_actions"] = next_actions;
  }
  if (!details.empty()) {
    value["details"] = details;
  }
  return value;
}

std::string McpError::render() const {
  std::string text = "ERROR (";
  text += mcp_error_class_name(error_class);
  text += "): ";
  text += summary;
  if (!next_actions.empty()) {
    text += "\nnext_actions: ";
    for (std::size_t i = 0; i < next_actions.size(); ++i) {
      if (i > 0) {
        text += ", ";
      }
      text += next_actions[i];
    }
  }
  return text;
}

McpError normalize_rpc_error(const nlohmann::json& error) {
  int code = 0;
  std::string message = "MCP request failed";
  nlohmann::json data = nlohmann::json();
  if (error.is_object()) {
    if (error.contains("code") && error.at("code").is_number()) {
      code = error.at("code").get<int>();
    }
    if (error.contains("message") && error.at("message").is_string()) {
      message = error.at("message").get<std::string>();
    }
    if (error.contains("data")) {
      data = error.at("data");
    }
  } else if (error.is_string()) {
    message = error.get<std::string>();
  }

  McpErrorClass error_class = McpErrorClass::Protocol;
  std::vector<std::string> next_actions;
  if (code == -32601) {
    error_class = McpErrorClass::Protocol;
    next_actions = {"check that the MCP server supports this method"};
  } else if (code == -32602) {
    error_class = McpErrorClass::Protocol;
    next_actions = {"fix the tool arguments against the input schema"};
  } else if (code == -32700 || code == -32600) {
    error_class = McpErrorClass::Protocol;
    next_actions = {"check the JSON-RPC message framing"};
  } else if (code <= -32000 && code >= -32099) {
    error_class = McpErrorClass::Server;
    next_actions = {"inspect the MCP server logs", "retry the request"};
  } else if (code != 0) {
    error_class = McpErrorClass::Tool;
    next_actions = {"inspect the tool arguments", "retry with corrected input"};
  }

  nlohmann::json details = nlohmann::json::object();
  details["code"] = code;
  if (!data.is_null()) {
    details["data"] = data;
  }
  return McpError::make(error_class, message, std::move(next_actions),
                        std::move(details));
}

std::string McpToolInfo::qualified_name() const {
  if (server.empty()) {
    return name;
  }
  return "mcp__" + server + "__" + name;
}

nlohmann::json McpToolResult::to_json() const {
  nlohmann::json value = {{"ok", ok}};
  if (ok) {
    value["text"] = text;
    if (!structured.is_null()) {
      value["structuredContent"] = structured;
    }
    value["isError"] = is_error;
    value["truncated"] = truncated;
    value["jsonProjected"] = json_projected;
    value["originalBytes"] = original_bytes;
    if (!full_log_path.empty()) {
      value["fullLogPath"] = full_log_path;
    }
  } else {
    value["error"] = error.to_json();
    if (!text.empty()) {
      value["text"] = text;
    }
  }
  return value;
}

void extract_tool_content(const nlohmann::json& payload, McpToolResult* result) {
  if (result == nullptr || !payload.is_object()) {
    return;
  }
  if (payload.contains("isError") && payload.at("isError").is_boolean()) {
    result->is_error = payload.at("isError").get<bool>();
  }
  if (payload.contains("structuredContent")) {
    result->structured = payload.at("structuredContent");
  }

  std::string text;
  const auto content = payload.find("content");
  if (content != payload.end() && content->is_array()) {
    for (const auto& item : *content) {
      if (!item.is_object()) {
        if (item.is_string()) {
          text += item.get<std::string>();
          text.push_back('\n');
        }
        continue;
      }
      const std::string type = item.value("type", std::string());
      if (type == "text") {
        text += item.value("text", std::string());
        text.push_back('\n');
      } else if (type == "image" || type == "audio") {
        text += "[";
        text += type;
        text += ": ";
        text += item.value("mimeType", std::string("unknown"));
        const auto data = item.find("data");
        if (data != item.end() && data->is_string()) {
          text += ", ";
          text += std::to_string(data->get<std::string>().size());
          text += " base64 chars";
        }
        text += "]\n";
      } else if (type == "resource") {
        const auto resource = item.find("resource");
        if (resource != item.end() && resource->is_object()) {
          const std::string uri = resource->value("uri", std::string());
          if (resource->contains("text") && resource->at("text").is_string()) {
            text += resource->at("text").get<std::string>();
            text.push_back('\n');
          } else {
            text += "[resource: ";
            text += uri.empty() ? std::string("unknown") : uri;
            text += "]\n";
          }
        }
      } else if (type == "resource_link") {
        text += "[resource_link: ";
        text += item.value("uri", item.value("name", std::string("unknown")));
        text += "]\n";
      } else {
        text += item.dump();
        text.push_back('\n');
      }
    }
  }

  if (!text.empty() && text.back() == '\n') {
    text.pop_back();
  }
  if (text.empty() && !result->structured.is_null()) {
    text = result->structured.dump();
  }
  result->text = std::move(text);
  result->original_bytes = result->text.size();
}

McpToolResult project_mcp_result(McpToolResult result,
                                 const McpProjectionOptions& options) {
  result.original_bytes = result.text.size();
  if (!options.enabled) {
    return result;
  }

  exec::ProjectionOptions projection;
  projection.max_bytes = options.max_bytes;
  projection.head_lines = options.head_lines;
  projection.tail_lines = options.tail_lines;
  projection.full_log_path = options.full_log_path;

  if (!options.fields.empty()) {
    projection.json_fields = options.fields;
    projection.json_projection = true;
    if (!result.structured.is_null() && result.structured.is_object()) {
      const exec::ProjectedOutput projected =
          exec::project_output(result.structured.dump(), projection);
      result.text = projected.text;
      result.truncated = projected.truncated;
      result.json_projected = projected.json_projected;
      result.total_lines = projected.total_lines;
      result.original_bytes = projected.original_bytes;
      return result;
    }
  }

  const exec::ProjectedOutput projected =
      exec::project_output(result.text, projection);
  result.text = projected.text;
  result.truncated = projected.truncated;
  result.json_projected = projected.json_projected;
  result.total_lines = projected.total_lines;
  result.original_bytes = projected.original_bytes;
  return result;
}

}  // namespace kantoku::mcp
