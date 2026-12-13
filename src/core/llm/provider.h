#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/platform.h"

namespace kantoku::llm {

struct ToolCall {
  std::string id;
  std::string name;
  std::string arguments;
};

struct Usage {
  long long input_tokens = 0;
  long long output_tokens = 0;
  long long cache_read_input_tokens = 0;
  long long cache_creation_input_tokens = 0;

  long long total_tokens() const { return input_tokens + output_tokens; }
};

enum class LlmEventType { TextDelta, ToolCall, Usage, Error, Done };

struct LlmEvent {
  LlmEventType type = LlmEventType::TextDelta;
  std::string text;
  ToolCall tool_call;
  Usage usage;
  std::string error;
  std::string error_class;

  static LlmEvent make_text(std::string delta);
  static LlmEvent make_tool_call(ToolCall call);
  static LlmEvent make_usage(Usage usage);
  static LlmEvent make_error(std::string message, std::string error_class);
  static LlmEvent make_done();
};

enum class ContentBlockType { Text, ToolUse, ToolResult, Image, Thinking };

struct ContentBlock {
  ContentBlockType type = ContentBlockType::Text;
  std::string text;
  std::string id;
  std::string name;
  nlohmann::json input = nlohmann::json::object();
  std::string tool_use_id;
  bool is_error = false;
  std::string media_type;
  std::string data;
};

struct LlmMessage {
  std::string role;
  std::string content;
  std::string name;
  std::string tool_call_id;
  // Canonical block form. When empty, the message is a single text block
  // (role "tool" with a tool_call_id becomes a tool_result block).
  std::vector<ContentBlock> blocks;
};

struct LlmTool {
  std::string name;
  std::string description;
  nlohmann::json parameters = nlohmann::json::object();
};

struct LlmRequest {
  std::string model;
  std::string system;
  std::vector<LlmMessage> messages;
  std::vector<LlmTool> tools;
  double temperature = 0.0;
  int max_tokens = 0;
  std::string session_id;
};

enum class ProviderKind { OpenAi, Anthropic };

struct RetryOptions {
  int max_attempts = 3;
  int initial_delay_ms = 250;
  int max_delay_ms = 4000;
  double multiplier = 2.0;
  std::function<void(int)> sleeper;
};

struct ProviderConfig {
  ProviderKind kind = ProviderKind::OpenAi;
  std::string base_url;
  std::string api_key_spec;
  std::string anthropic_version = "2023-06-01";
  int timeout_ms = 30000;
  std::vector<std::pair<std::string, std::string>> extra_headers;
  RetryOptions retry;
};

enum class StreamStatus { Completed, Canceled, Failed };

struct StreamResult {
  StreamStatus status = StreamStatus::Failed;
  Usage usage;
  std::string error;
  std::string error_class;
};

using EventCallback = std::function<void(const LlmEvent&)>;
using AbortPredicate = std::function<bool()>;

class ILlmProvider {
 public:
  virtual ~ILlmProvider() = default;
  virtual ProviderKind kind() const = 0;
  virtual StreamResult stream(const LlmRequest& request,
                              const EventCallback& on_event,
                              const AbortPredicate& is_cancelled) = 0;
};

struct ApiKeyResolution {
  bool ok = true;
  bool configured = false;
  std::string key;
  std::string error;
};

ApiKeyResolution resolve_api_key(std::string_view spec);

// Replaces the {session_id} placeholder in a provider header value. Providers
// with their own session routing (for example OpenCode) declare the header in
// the catalog JSON; the session id is supplied per request.
std::string resolve_header_template(std::string_view value,
                                    std::string_view session_id,
                                    std::string_view fallback);

std::unique_ptr<ILlmProvider> make_provider(const ProviderConfig& config,
                                            platform::IHttpClient& http);

std::string sanitize_error(std::string_view text, std::string_view secret);

}  // namespace kantoku::llm
