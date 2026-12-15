#include "core/agent/context_assembler.h"

#include <deque>
#include <map>
#include <utility>

#include "core/agent/agent_config.h"

namespace kantoku::agent {
namespace {

std::string json_string(const nlohmann::json& object, const char* key) {
  if (!object.is_object()) {
    return {};
  }
  const auto it = object.find(key);
  if (it == object.end() || it->is_null() || !it->is_string()) {
    return {};
  }
  return it->get<std::string>();
}

bool parse_tool_marker(const std::string& content, std::string_view prefix,
                       std::string& name, std::string& body) {
  if (std::string_view(content).rfind(prefix, 0) != 0) {
    return false;
  }
  const std::size_t close = content.find(']', prefix.size());
  if (close == std::string::npos) {
    return false;
  }
  name = content.substr(prefix.size(), close - prefix.size());
  if (name.empty()) {
    return false;
  }
  std::size_t start = close + 1;
  if (start < content.size() && content[start] == '\n') {
    ++start;
  }
  body = content.substr(start);
  return true;
}

std::int64_t estimate_tool(const llm::LlmTool& tool) {
  std::int64_t tokens = estimate_tokens(tool.name);
  tokens += estimate_tokens(tool.description);
  if (!tool.parameters.is_null()) {
    tokens += estimate_tokens(tool.parameters.dump());
  }
  return tokens;
}

}  // namespace

ContextAssembler::ContextAssembler(std::string static_prefix)
    : static_prefix_(std::move(static_prefix)) {}

std::string ContextAssembler::content_to_text(const nlohmann::json& content) {
  if (content.is_null()) {
    return {};
  }
  if (content.is_string()) {
    return content.get<std::string>();
  }
  if (content.is_array()) {
    std::string result;
    for (const auto& part : content) {
      if (part.is_string()) {
        if (!result.empty()) {
          result.push_back('\n');
        }
        result += part.get<std::string>();
        continue;
      }
      if (part.is_object()) {
        const std::string text = json_string(part, "text");
        if (!text.empty()) {
          if (!result.empty()) {
            result.push_back('\n');
          }
          result += text;
        }
      }
    }
    return result;
  }
  if (content.is_object()) {
    const std::string text = json_string(content, "text");
    if (!text.empty()) {
      return text;
    }
    return content.dump();
  }
  return content.dump();
}

bool ContextAssembler::is_ephemeral_content(std::string_view content) {
  return content.rfind(kEphemeralBriefMarker, 0) == 0;
}

AssembledContext ContextAssembler::assemble(
    const session::Session& session, const std::vector<llm::LlmTool>& tools,
    const std::string& ephemeral_brief, const std::string& leaf,
    const std::string& leading_brief) const {
  AssembledContext context;
  context.system = static_prefix_;
  context.tools = tools;

  const auto items = session.build_context(leaf);
  std::map<std::string, std::deque<std::string>> pending_tool_calls;
  std::size_t synthetic_tool_id = 0;
  for (const auto& item : items) {
    if (!item.message.is_object()) {
      continue;
    }
    const std::string role = json_string(item.message, "role");
    const std::string content =
        content_to_text(item.message.contains("content")
                            ? item.message.at("content")
                            : nlohmann::json());
    if (is_ephemeral_content(content)) {
      ++context.ephemeral_excluded;
      continue;
    }
    if (content.empty()) {
      continue;
    }

    // Session files persist tool exchanges as plain text markers. Rebuild the
    // structured tool_use/tool_result blocks before sending history back to the
    // model so it keeps using the native tool-calling protocol instead of
    // imitating the marker syntax as final answer text.
    std::string tool_name;
    std::string tool_payload;
    if (role == "assistant" &&
        parse_tool_marker(content, "[TOOL CALL ", tool_name, tool_payload)) {
      llm::LlmMessage message;
      message.role = "assistant";
      message.content = content;
      llm::ContentBlock block;
      block.type = llm::ContentBlockType::ToolUse;
      block.name = tool_name;
      std::string call_id = item.entryId.empty()
                                ? "hist_call_" + std::to_string(++synthetic_tool_id)
                                : "hist_" + item.entryId;
      block.id = call_id;
      block.input = nlohmann::json::object();
      if (!tool_payload.empty()) {
        try {
          nlohmann::json parsed = nlohmann::json::parse(tool_payload);
          if (parsed.is_object()) {
            block.input = std::move(parsed);
          } else {
            block.input = {{"arguments", tool_payload}};
          }
        } catch (const nlohmann::json::exception&) {
          block.input = {{"arguments", tool_payload}};
        }
      }
      pending_tool_calls[tool_name].push_back(call_id);
      message.blocks.push_back(std::move(block));
      context.messages.push_back(std::move(message));
      continue;
    }
    if (role == "user" &&
        parse_tool_marker(content, "[TOOL RESULT ", tool_name, tool_payload)) {
      auto pending = pending_tool_calls.find(tool_name);
      if (pending != pending_tool_calls.end() && !pending->second.empty()) {
        const std::string call_id = pending->second.front();
        pending->second.pop_front();
        llm::LlmMessage message;
        message.role = "tool";
        message.name = tool_name;
        message.tool_call_id = call_id;
        message.content = content;
        llm::ContentBlock block;
        block.type = llm::ContentBlockType::ToolResult;
        block.tool_use_id = call_id;
        block.text = tool_payload;
        block.is_error = tool_payload.rfind("ERROR (", 0) == 0;
        message.blocks.push_back(std::move(block));
        context.messages.push_back(std::move(message));
        continue;
      }
    }

    llm::LlmMessage message;
    message.role = role.empty() ? "user" : role;
    message.content = content;
    message.name = json_string(item.message, "name");
    message.tool_call_id = json_string(item.message, "tool_call_id");
    context.messages.push_back(std::move(message));
  }

  if (!leading_brief.empty()) {
    llm::LlmMessage leading;
    leading.role = "user";
    leading.content =
        std::string(kEphemeralBriefMarker) + "\n" + leading_brief;
    context.messages.insert(context.messages.begin(), std::move(leading));
  }

  if (!ephemeral_brief.empty()) {
    llm::LlmMessage ephemeral;
    ephemeral.role = "user";
    ephemeral.content = std::string(kEphemeralBriefMarker) + "\n" + ephemeral_brief;
    context.messages.push_back(std::move(ephemeral));
  }

  context.estimated_tokens = estimate_context_tokens(context);
  return context;
}

std::int64_t estimate_context_tokens(const AssembledContext& context) {
  std::int64_t tokens = estimate_tokens(context.system);
  for (const auto& tool : context.tools) {
    tokens += estimate_tool(tool);
  }
  for (const auto& message : context.messages) {
    tokens += estimate_tokens(message.role);
    tokens += estimate_tokens(message.content);
    tokens += estimate_tokens(message.name);
  }
  return tokens;
}

std::int64_t estimate_fixed_tokens(const std::string& system,
                                   const std::vector<llm::LlmTool>& tools,
                                   const std::string& ephemeral_brief) {
  std::int64_t tokens = estimate_tokens(system);
  for (const auto& tool : tools) {
    tokens += estimate_tool(tool);
  }
  if (!ephemeral_brief.empty()) {
    tokens += estimate_tokens(kEphemeralBriefMarker);
    tokens += estimate_tokens(ephemeral_brief);
  }
  return tokens;
}

}  // namespace kantoku::agent
