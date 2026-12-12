#include "core/llm/message_codec.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace kantoku::llm {
namespace {

constexpr std::size_t kMaxToolIdLength = 64;

bool is_tool_id_char(char value) {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
         (value >= '0' && value <= '9') || value == '_' || value == '-';
}

std::string fnv1a_hex(std::string_view text) {
  std::uint64_t hash = 14695981039346656037ull;
  for (char raw : text) {
    hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(raw));
    hash *= 1099511628211ull;
  }
  std::ostringstream out;
  out << std::hex << std::setfill('0') << std::setw(16) << hash;
  return out.str();
}

std::string join_text(const std::vector<ContentBlock>& blocks) {
  std::string text;
  for (const auto& block : blocks) {
    if (block.type == ContentBlockType::Text) {
      text += block.text;
    }
  }
  return text;
}

bool has_image(const std::vector<ContentBlock>& blocks) {
  return std::any_of(blocks.begin(), blocks.end(), [](const auto& block) {
    return block.type == ContentBlockType::Image;
  });
}

nlohmann::json openai_content_parts(const std::vector<ContentBlock>& blocks) {
  nlohmann::json parts = nlohmann::json::array();
  for (const auto& block : blocks) {
    if (block.type == ContentBlockType::Text) {
      parts.push_back({{"type", "text"}, {"text", block.text}});
    } else if (block.type == ContentBlockType::Image) {
      parts.push_back(
          {{"type", "image_url"},
           {"image_url",
            {{"url",
              "data:" + block.media_type + ";base64," + block.data}}}});
    }
  }
  return parts;
}

std::string flatten_tool_use(const ContentBlock& block) {
  std::string text = "[tool_call name=" + block.name +
                     " id=" + normalize_tool_id(block.id) + "] ";
  text += block.input.is_null() ? std::string("{}") : block.input.dump();
  return text;
}

std::string flatten_tool_result(const ContentBlock& block) {
  return "[tool_result id=" + normalize_tool_id(block.tool_use_id) +
         "] " + block.text;
}

struct PreparedMessage {
  std::string role;
  std::string name;
  std::vector<ContentBlock> blocks;
};

std::set<std::string> collect_tool_result_ids(
    const std::vector<LlmMessage>& messages) {
  std::set<std::string> ids;
  for (const auto& message : messages) {
    for (const auto& block : effective_blocks(message)) {
      if (block.type == ContentBlockType::ToolResult) {
        ids.insert(normalize_tool_id(block.tool_use_id));
      }
    }
  }
  return ids;
}

// Expands every message into blocks, inserts synthetic error results for
// orphan tool_use blocks and optionally flattens tools into plain text.
std::vector<PreparedMessage> prepare_messages(
    const std::vector<LlmMessage>& messages, const CodecOptions& options) {
  const std::set<std::string> result_ids = collect_tool_result_ids(messages);
  std::set<std::string> repaired;

  std::vector<PreparedMessage> prepared;
  prepared.reserve(messages.size());
  for (const auto& message : messages) {
    PreparedMessage entry;
    entry.role = message.role;
    entry.name = message.name;
    entry.blocks = effective_blocks(message);
    prepared.push_back(std::move(entry));

    std::vector<ContentBlock> synthetic;
    for (const auto& block : prepared.back().blocks) {
      if (block.type != ContentBlockType::ToolUse) {
        continue;
      }
      const std::string id = normalize_tool_id(block.id);
      if (result_ids.count(id) != 0 || !repaired.insert(id).second) {
        continue;
      }
      ContentBlock repair;
      repair.type = ContentBlockType::ToolResult;
      repair.tool_use_id = block.id;
      repair.text = "(no result: interrupted)";
      repair.is_error = true;
      synthetic.push_back(std::move(repair));
    }
    if (!synthetic.empty()) {
      PreparedMessage repair_message;
      repair_message.role = "tool";
      repair_message.blocks = std::move(synthetic);
      prepared.push_back(std::move(repair_message));
    }
  }

  if (options.flatten_tools) {
    for (auto& entry : prepared) {
      for (auto& block : entry.blocks) {
        if (block.type == ContentBlockType::ToolUse) {
          const std::string text = flatten_tool_use(block);
          block.type = ContentBlockType::Text;
          block.text = text;
        } else if (block.type == ContentBlockType::ToolResult) {
          const std::string text = flatten_tool_result(block);
          block.type = ContentBlockType::Text;
          block.text = text;
        }
      }
    }
  }
  return prepared;
}

}  // namespace

std::vector<ContentBlock> effective_blocks(const LlmMessage& message) {
  if (!message.blocks.empty()) {
    return message.blocks;
  }
  ContentBlock block;
  if (message.role == "tool" && !message.tool_call_id.empty()) {
    block.type = ContentBlockType::ToolResult;
    block.tool_use_id = message.tool_call_id;
    block.text = message.content;
  } else {
    block.type = ContentBlockType::Text;
    block.text = message.content;
  }
  return {std::move(block)};
}

std::string normalize_tool_id(std::string_view id) {
  std::string sanitized;
  sanitized.reserve(id.size());
  bool changed = false;
  for (char value : id) {
    if (is_tool_id_char(value)) {
      sanitized.push_back(value);
    } else {
      sanitized.push_back('_');
      changed = true;
    }
  }

  if (!changed && !sanitized.empty() && sanitized.size() <= kMaxToolIdLength) {
    return sanitized;
  }

  const std::string suffix = "_" + fnv1a_hex(id);
  const std::size_t prefix_length =
      kMaxToolIdLength > suffix.size() ? kMaxToolIdLength - suffix.size() : 0;
  if (sanitized.size() > prefix_length) {
    sanitized.resize(prefix_length);
  }
  return sanitized + suffix;
}

nlohmann::json to_openai_messages(const std::string& system,
                                  const std::vector<LlmMessage>& messages,
                                  const CodecOptions& options) {
  nlohmann::json output = nlohmann::json::array();
  if (!system.empty()) {
    output.push_back({{"role", "system"}, {"content", system}});
  }

  for (const auto& entry : prepare_messages(messages, options)) {
    std::vector<ContentBlock> content_blocks;
    std::vector<ContentBlock> tool_uses;
    std::vector<ContentBlock> tool_results;
    for (const auto& block : entry.blocks) {
      switch (block.type) {
        case ContentBlockType::Text:
        case ContentBlockType::Image:
          content_blocks.push_back(block);
          break;
        case ContentBlockType::ToolUse:
          tool_uses.push_back(block);
          break;
        case ContentBlockType::ToolResult:
          tool_results.push_back(block);
          break;
        case ContentBlockType::Thinking:
          break;
      }
    }

    for (const auto& result : tool_results) {
      nlohmann::json tool_message;
      tool_message["role"] = "tool";
      tool_message["tool_call_id"] = normalize_tool_id(result.tool_use_id);
      tool_message["content"] = result.text;
      if (!entry.name.empty()) {
        tool_message["name"] = entry.name;
      }
      output.push_back(std::move(tool_message));
    }

    if (!tool_uses.empty()) {
      nlohmann::json assistant;
      assistant["role"] = "assistant";
      if (has_image(content_blocks)) {
        assistant["content"] = openai_content_parts(content_blocks);
      } else {
        assistant["content"] = join_text(content_blocks);
      }
      nlohmann::json calls = nlohmann::json::array();
      for (const auto& use : tool_uses) {
        calls.push_back(
            {{"id", normalize_tool_id(use.id)},
             {"type", "function"},
             {"function",
              {{"name", use.name},
               {"arguments",
                use.input.is_null() ? std::string("{}") : use.input.dump()}}}});
      }
      assistant["tool_calls"] = std::move(calls);
      output.push_back(std::move(assistant));
    } else if (!content_blocks.empty()) {
      nlohmann::json message;
      std::string role = entry.role;
      if (options.flatten_tools && role == "tool") {
        role = "user";
      }
      message["role"] = std::move(role);
      if (has_image(content_blocks)) {
        message["content"] = openai_content_parts(content_blocks);
      } else {
        message["content"] = join_text(content_blocks);
      }
      if (!entry.name.empty()) {
        message["name"] = entry.name;
      }
      output.push_back(std::move(message));
    }
  }
  return output;
}

nlohmann::json to_anthropic_messages(const std::vector<LlmMessage>& messages,
                                    const CodecOptions& options) {
  struct Turn {
    std::string role;
    std::vector<nlohmann::json> blocks;
  };

  std::vector<Turn> turns;
  for (const auto& entry : prepare_messages(messages, options)) {
    if (entry.role == "system") {
      continue;
    }

    std::vector<nlohmann::json> blocks;
    bool has_tool_result = false;
    bool has_tool_use = false;
    for (const auto& block : entry.blocks) {
      switch (block.type) {
        case ContentBlockType::Text:
          if (!block.text.empty()) {
            blocks.push_back({{"type", "text"}, {"text", block.text}});
          }
          break;
        case ContentBlockType::ToolUse:
          has_tool_use = true;
          blocks.push_back(
              {{"type", "tool_use"},
               {"id", normalize_tool_id(block.id)},
               {"name", block.name},
               {"input", block.input.is_null() ? nlohmann::json::object()
                                               : block.input}});
          break;
        case ContentBlockType::ToolResult: {
          has_tool_result = true;
          nlohmann::json result = {{"type", "tool_result"},
                                   {"tool_use_id",
                                    normalize_tool_id(block.tool_use_id)},
                                   {"content", block.text}};
          if (block.is_error) {
            result["is_error"] = true;
          }
          blocks.push_back(std::move(result));
          break;
        }
        case ContentBlockType::Image:
          blocks.push_back({{"type", "image"},
                            {"source",
                             {{"type", "base64"},
                              {"media_type", block.media_type},
                              {"data", block.data}}}});
          break;
        case ContentBlockType::Thinking:
          break;
      }
    }
    if (blocks.empty()) {
      continue;
    }

    std::string role = entry.role;
    if (has_tool_result) {
      role = "user";
    } else if (has_tool_use) {
      role = "assistant";
    } else if (role != "assistant") {
      role = "user";
    }

    if (!turns.empty() && turns.back().role == role) {
      for (auto& block : blocks) {
        turns.back().blocks.push_back(std::move(block));
      }
    } else {
      Turn turn;
      turn.role = std::move(role);
      turn.blocks = std::move(blocks);
      turns.push_back(std::move(turn));
    }
  }

  if (!turns.empty() && turns.front().role != "user") {
    Turn preface;
    preface.role = "user";
    preface.blocks.push_back({{"type", "text"}, {"text", "(continued)"}});
    turns.insert(turns.begin(), std::move(preface));
  }

  nlohmann::json output = nlohmann::json::array();
  for (auto& turn : turns) {
    if (turn.role == "user" && turn.blocks.size() > 1) {
      // Anthropic expects tool_result blocks before any other user content.
      std::stable_partition(turn.blocks.begin(), turn.blocks.end(),
                            [](const nlohmann::json& block) {
                              return block.value("type", "") == "tool_result";
                            });
    }
    nlohmann::json content;
    if (turn.blocks.size() == 1 &&
        turn.blocks.front().value("type", "") == "text") {
      content = turn.blocks.front().at("text");
    } else {
      content = nlohmann::json::array();
      for (auto& block : turn.blocks) {
        content.push_back(std::move(block));
      }
    }
    output.push_back({{"role", turn.role}, {"content", std::move(content)}});
  }
  return output;
}

}  // namespace kantoku::llm
