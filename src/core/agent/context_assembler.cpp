#include "core/agent/context_assembler.h"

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
