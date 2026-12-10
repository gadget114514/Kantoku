#include "core/tools/tool.h"

#include <utility>

namespace kantoku::tools {

ToolResult ToolResult::success(std::string content) {
  ToolResult result;
  result.ok = true;
  result.content = std::move(content);
  return result;
}

ToolResult ToolResult::failure(std::string error, std::string error_class) {
  ToolResult result;
  result.ok = false;
  result.error = std::move(error);
  result.error_class =
      error_class.empty() ? std::string("tool_error") : std::move(error_class);
  return result;
}

ToolResult ToolResult::failure(std::string error, std::string error_class,
                               std::vector<std::string> next_actions) {
  ToolResult result = failure(std::move(error), std::move(error_class));
  result.next_actions = std::move(next_actions);
  return result;
}

nlohmann::json ToolResult::to_json() const {
  nlohmann::json value = {{"ok", ok}};
  if (ok) {
    value["content"] = content;
  } else {
    value["error"] = error;
    value["error_class"] = error_class;
    if (!next_actions.empty()) {
      value["next_actions"] = next_actions;
    }
  }
  return value;
}

std::string ToolResult::render_error() const {
  std::string text = "ERROR (" + error_class + "): " + error;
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

}  // namespace kantoku::tools
