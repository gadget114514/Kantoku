#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/llm/provider.h"
#include "core/session/session.h"

namespace kantoku::agent {

inline constexpr std::string_view kEphemeralBriefMarker = "[[EPHEMERAL:BRIEF]]";

struct AssembledContext {
  std::string system;
  std::vector<llm::LlmMessage> messages;
  std::vector<llm::LlmTool> tools;
  std::size_t ephemeral_excluded = 0;
  std::int64_t estimated_tokens = 0;
};

class ContextAssembler {
 public:
  explicit ContextAssembler(std::string static_prefix);

  const std::string& static_prefix() const { return static_prefix_; }

  AssembledContext assemble(const session::Session& session,
                            const std::vector<llm::LlmTool>& tools,
                            const std::string& ephemeral_brief = {},
                            const std::string& leaf = {},
                            const std::string& leading_brief = {}) const;

  static bool is_ephemeral_content(std::string_view content);
  static std::string content_to_text(const nlohmann::json& content);

 private:
  std::string static_prefix_;
};

std::int64_t estimate_context_tokens(const AssembledContext& context);
std::int64_t estimate_fixed_tokens(const std::string& system,
                                   const std::vector<llm::LlmTool>& tools,
                                   const std::string& ephemeral_brief);

}  // namespace kantoku::agent
