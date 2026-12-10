#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::supervisor {

// One supervisor turn is exactly one action: a tool call, a grouped
// dispatch, or a final report (design §3.5).
enum class ActionKind { Tool, Dispatch, Final, Invalid };

std::string_view action_kind_name(ActionKind kind);

struct SupervisorAction {
  ActionKind kind = ActionKind::Invalid;
  std::string tool_name;
  nlohmann::json arguments = nlohmann::json::object();
  std::string text;
};

// Raw provider output for one turn.
struct SupervisorResponse {
  std::string text;
  std::vector<llm::ToolCall> tool_calls;
  llm::Usage usage;
  std::string error;
};

struct SupervisorPrompt {
  std::string system;
  std::vector<llm::LlmMessage> messages;
  std::vector<llm::LlmTool> tools;
  std::string model;
};

class ISupervisorLlm {
 public:
  virtual ~ISupervisorLlm() = default;
  virtual SupervisorResponse respond(const SupervisorPrompt& prompt) = 0;
};

// Normalized error handed back to the supervisor LLM (design §3.4).
struct ErrorInfo {
  std::string error_class;
  std::string summary;
  std::vector<std::string> next_actions;

  nlohmann::json to_json() const;
  std::string render() const;
};

std::string trim(std::string_view text);
std::string lowercase(std::string value);
std::string truncate_bytes(std::string_view text, std::size_t max_bytes);
std::string join(const std::vector<std::string>& parts,
                 std::string_view separator);

}  // namespace kantoku::supervisor
