#include <cctype>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/llm/provider_internal.h"

namespace kantoku::llm::detail {
namespace {

bool has_value(const nlohmann::json& object, const char* key) {
  return object.is_object() && object.contains(key) && !object.at(key).is_null();
}

long long read_integer(const nlohmann::json& object, const char* key,
                       long long fallback = 0) {
  if (!has_value(object, key) || !object.at(key).is_number_integer()) {
    return fallback;
  }
  return object.at(key).get<long long>();
}

std::string read_string(const nlohmann::json& object, const char* key,
                        std::string fallback = {}) {
  if (!has_value(object, key) || !object.at(key).is_string()) {
    return fallback;
  }
  return object.at(key).get<std::string>();
}

class OpenAiProvider final : public ILlmProvider {
 public:
  OpenAiProvider(const ProviderConfig& config, platform::IHttpClient& http,
                 std::string api_key)
      : config_(config), http_(http), api_key_(std::move(api_key)) {}

  ProviderKind kind() const override { return ProviderKind::OpenAi; }

  StreamResult stream(const LlmRequest& request, const EventCallback& on_event,
                      const AbortPredicate& is_cancelled) override {
    Usage usage;

    platform::HttpRequest http_request;
    http_request.method = "POST";
    http_request.url =
        join_url(config_.base_url, "/chat/completions");
    http_request.timeout_ms = config_.timeout_ms;
    http_request.headers.emplace_back("Content-Type", "application/json");
    http_request.headers.emplace_back("Accept", "text/event-stream");
    if (!api_key_.empty()) {
      http_request.headers.emplace_back("Authorization", "Bearer " + api_key_);
    }
    for (const auto& header : config_.extra_headers) {
      http_request.headers.push_back(header);
    }
    if (config_.base_url.find("opencode.ai") != std::string_view::npos) {
      auto has_session_header = [&]() {
        for (const auto& header : http_request.headers) {
          if (header.first.size() == 18) {
            std::string lower = header.first;
            for (char& ch : lower) {
              ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (lower == "x-opencode-session") {
              return true;
            }
          }
        }
        return false;
      };
      if (!has_session_header()) {
        http_request.headers.emplace_back(
            "x-opencode-session",
            request.session_id.empty() ? "kantoku-default"
                                       : request.session_id);
      }
    }
    http_request.body = build_body(request, config_.base_url).dump();

    std::map<int, ToolCall> tool_calls;
    bool done = false;
    bool saw_error = false;
    std::string error_message;
    std::string error_class;

    auto flush_tools = [&]() {
      for (auto& [index, call] : tool_calls) {
        (void)index;
        if (call.arguments.empty()) {
          call.arguments = "{}";
        }
        if (on_event) {
          on_event(LlmEvent::make_tool_call(call));
        }
      }
      tool_calls.clear();
    };

    auto handle_event = [&](const SseEvent& sse) {
      if (sse.data == "[DONE]") {
        flush_tools();
        if (!done) {
          done = true;
          if (on_event) {
            on_event(LlmEvent::make_done());
          }
        }
        return;
      }

      const nlohmann::json document = parse_json_or_null(sse.data);
      if (!document.is_object()) {
        return;
      }

      if (document.contains("error") && !document.at("error").is_null()) {
        saw_error = true;
        error_message = extract_error_message(document.at("error"));
        if (error_message.empty()) {
          error_message = "provider returned an error";
        }
        if (document.at("error").is_object()) {
          error_class = read_string(document.at("error"), "type",
                                    "provider_error");
        } else {
          error_class = "provider_error";
        }
        if (on_event) {
          on_event(LlmEvent::make_error(
              sanitize_error(error_message, api_key_), error_class));
        }
        return;
      }

      if (has_value(document, "usage")) {
        const auto& node = document.at("usage");
        usage.input_tokens = read_integer(node, "prompt_tokens");
        usage.output_tokens = read_integer(node, "completion_tokens");
        if (has_value(node, "prompt_tokens_details")) {
          usage.cache_read_input_tokens =
              read_integer(node.at("prompt_tokens_details"), "cached_tokens");
        }
        if (has_value(node, "cache_read_input_tokens")) {
          usage.cache_read_input_tokens =
              read_integer(node, "cache_read_input_tokens");
        }
        if (has_value(node, "cache_creation_input_tokens")) {
          usage.cache_creation_input_tokens =
              read_integer(node, "cache_creation_input_tokens");
        }
        if (on_event) {
          on_event(LlmEvent::make_usage(usage));
        }
      }

      if (!has_value(document, "choices") ||
          !document.at("choices").is_array() ||
          document.at("choices").empty()) {
        return;
      }

      const auto& choice = document.at("choices").front();
      if (has_value(choice, "delta")) {
        const auto& delta = choice.at("delta");
        if (has_value(delta, "content")) {
          const auto& content = delta.at("content");
          if (content.is_string()) {
            const std::string text = content.get<std::string>();
            if (!text.empty() && on_event) {
              on_event(LlmEvent::make_text(text));
            }
          } else if (content.is_array()) {
            for (const auto& part : content) {
              const std::string text = read_string(part, "text");
              if (!text.empty() && on_event) {
                on_event(LlmEvent::make_text(text));
              }
            }
          }
        }

        if (has_value(delta, "tool_calls") &&
            delta.at("tool_calls").is_array()) {
          for (const auto& call : delta.at("tool_calls")) {
            const int index = static_cast<int>(read_integer(call, "index"));
            ToolCall& state = tool_calls[index];
            const std::string id = read_string(call, "id");
            if (!id.empty()) {
              state.id = id;
            }
            if (has_value(call, "function")) {
              const auto& function = call.at("function");
              const std::string name = read_string(function, "name");
              if (!name.empty()) {
                state.name = name;
              }
              if (has_value(function, "arguments")) {
                const auto& arguments = function.at("arguments");
                if (arguments.is_string()) {
                  state.arguments += arguments.get<std::string>();
                }
              }
            }
          }
        }
      }

      if (has_value(choice, "finish_reason")) {
        flush_tools();
      }
    };

    const SseStreamOutcome outcome = stream_sse(
        http_, http_request, is_cancelled, config_.retry, handle_event);

    StreamResult result;
    result.usage = usage;
    result.status = outcome.status;

    if (outcome.status == StreamStatus::Completed && !saw_error) {
      flush_tools();
      if (!done) {
        done = true;
        if (on_event) {
          on_event(LlmEvent::make_done());
        }
      }
    }

    if (saw_error) {
      result.status = StreamStatus::Failed;
      result.error = sanitize_error(error_message, api_key_);
      result.error_class = error_class;
    } else if (outcome.status == StreamStatus::Failed) {
      result.error = sanitize_error(outcome.error, api_key_);
      result.error_class = "network_error";
    }

    return result;
  }

 private:
  static std::string normalize_model(std::string_view model,
                                     std::string_view base_url) {
    if (base_url.find("opencode.ai") != std::string_view::npos) {
      if (model.rfind("opencode-go/", 0) == 0 && model.size() > 12) {
        return std::string(model.substr(12));
      }
      if (model.rfind("opencode/", 0) == 0 && model.size() > 9) {
        return std::string(model.substr(9));
      }
    }
    return std::string(model);
  }

  static nlohmann::json build_body(const LlmRequest& request,
                                   std::string_view base_url) {
    nlohmann::json body;
    body["model"] = normalize_model(request.model, base_url);
    body["stream"] = true;
    body["stream_options"] = {{"include_usage", true}};

    nlohmann::json messages = nlohmann::json::array();
    if (!request.system.empty()) {
      messages.push_back({{"role", "system"}, {"content", request.system}});
    }
    for (const auto& message : request.messages) {
      nlohmann::json entry;
      entry["role"] = message.role;
      entry["content"] = message.content;
      if (!message.name.empty()) {
        entry["name"] = message.name;
      }
      if (!message.tool_call_id.empty()) {
        entry["tool_call_id"] = message.tool_call_id;
      }
      messages.push_back(std::move(entry));
    }
    body["messages"] = std::move(messages);

    if (!request.tools.empty()) {
      nlohmann::json tools = nlohmann::json::array();
      for (const auto& tool : request.tools) {
        tools.push_back({{"type", "function"},
                         {"function",
                          {{"name", tool.name},
                           {"description", tool.description},
                           {"parameters", tool.parameters}}}});
      }
      body["tools"] = std::move(tools);
    }

    if (request.temperature > 0.0) {
      body["temperature"] = request.temperature;
    }
    if (request.max_tokens > 0) {
      body["max_tokens"] = request.max_tokens;
    }
    return body;
  }

  ProviderConfig config_;
  platform::IHttpClient& http_;
  std::string api_key_;
};

}  // namespace

std::unique_ptr<ILlmProvider> make_openai_provider(const ProviderConfig& config,
                                                   platform::IHttpClient& http,
                                                   std::string api_key) {
  return std::make_unique<OpenAiProvider>(config, http, std::move(api_key));
}

}  // namespace kantoku::llm::detail
