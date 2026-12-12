#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::llm {

// Expands a message into its canonical blocks. Messages without explicit
// blocks are treated as a single text block; legacy tool messages (role
// "tool" plus tool_call_id) become a tool_result block.
std::vector<ContentBlock> effective_blocks(const LlmMessage& message);

// Maps an arbitrary tool id onto [A-Za-z0-9_-]{1,64}. Deterministic: invalid
// characters are replaced and a hash suffix is appended when the id was
// changed or truncated, so distinct ids stay distinct.
std::string normalize_tool_id(std::string_view id);

struct CodecOptions {
  bool flatten_tools = false;
};

// OpenAI chat-completions message array. Assistant tool_use blocks become
// tool_calls[], tool_result blocks become separate role:"tool" messages,
// thinking is dropped and images become image_url data URI parts.
nlohmann::json to_openai_messages(const std::string& system,
                                  const std::vector<LlmMessage>& messages,
                                  const CodecOptions& options = {});

// Anthropic messages array. System messages are skipped (the system prompt
// is a top-level field), tool_result blocks move into role:"user" content,
// consecutive same-role messages are merged and the first message is forced
// to be user. Thinking is dropped.
nlohmann::json to_anthropic_messages(const std::vector<LlmMessage>& messages,
                                    const CodecOptions& options = {});

}  // namespace kantoku::llm
