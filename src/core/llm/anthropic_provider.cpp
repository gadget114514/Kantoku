#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/exec/json_utf8.h"
#include "core/llm/message_codec.h"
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

class AnthropicProvider final : public ILlmProvider {
 public:
  AnthropicProvider(const ProviderConfig& config, platform::IHttpClient& http,
                    std::string api_key)
      : config_(config), http_(http), api_key_(std::move(api_key)) {}

  ProviderKind kind() const override { return ProviderKind::Anthropic; }

  StreamResult stream(const LlmRequest& request, const EventCallback& on_event,
                      const AbortPredicate& is_cancelled) override {
    platform::HttpRequest http_request;
    http_request.method = "POST";
    http_request.url = join_url(config_.base_url, "/messages");
    http_request.timeout_ms = config_.timeout_ms;
    http_request.headers.emplace_back("Content-Type", "application/json");
    http_request.headers.emplace_back("Accept", "text/event-stream");
    http_request.headers.emplace_back("anthropic-version",
                                      config_.anthropic_version);
    if (!api_key_.empty()) {
      http_request.headers.emplace_back("x-api-key", api_key_);
    }
    for (const auto& header : config_.extra_headers) {
      http_request.headers.emplace_back(
          header.first, resolve_header_template(header.second,
                                                request.session_id,
                                                "kantoku-default"));
    }
    std::string body_warning;
    http_request.body = exec::dump_json_with_diagnostics(
        build_body(request), "Anthropic request body", &body_warning);
    if (!body_warning.empty()) {
      StreamResult result;
      result.status = StreamStatus::Failed;
      result.error = body_warning;
      result.error_class = "invalid_utf8";
      return result;
    }

    Usage usage;
    bool usage_seen = false;
    bool usage_emitted = false;
    bool done = false;
    bool saw_error = false;
    std::string error_message;
    std::string error_class;
    std::map<int, ToolCall> tool_calls;

    auto apply_usage = [&](const nlohmann::json& node) {
      if (!node.is_object()) {
        return;
      }
      usage.input_tokens =
          read_integer(node, "input_tokens", usage.input_tokens);
      usage.output_tokens =
          read_integer(node, "output_tokens", usage.output_tokens);
      usage.cache_read_input_tokens = read_integer(
          node, "cache_read_input_tokens", usage.cache_read_input_tokens);
      usage.cache_creation_input_tokens =
          read_integer(node, "cache_creation_input_tokens",
                       usage.cache_creation_input_tokens);
      usage_seen = true;
    };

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

    auto emit_usage = [&]() {
      if (usage_seen && !usage_emitted) {
        usage_emitted = true;
        if (on_event) {
          on_event(LlmEvent::make_usage(usage));
        }
      }
    };

    auto handle_event = [&](const SseEvent& sse) {
      const nlohmann::json document = parse_json_or_null(sse.data);
      std::string type = sse.event;
      if (type.empty() && document.is_object()) {
        type = read_string(document, "type");
      }

      if (type == "message_start" && document.is_object()) {
        if (has_value(document, "message")) {
          apply_usage(document.at("message").value("usage", nlohmann::json()));
        }
        return;
      }

      if (type == "content_block_start" && document.is_object()) {
        const int index = static_cast<int>(read_integer(document, "index"));
        if (has_value(document, "content_block")) {
          const auto& block = document.at("content_block");
          const std::string block_type = read_string(block, "type");
          if (block_type == "tool_use") {
            ToolCall& call = tool_calls[index];
            call.id = read_string(block, "id");
            call.name = read_string(block, "name");
            if (has_value(block, "input") && block.at("input").is_object() &&
                !block.at("input").empty()) {
              call.arguments = block.at("input").dump();
            }
          } else if (block_type == "text") {
            const std::string text = read_string(block, "text");
            if (!text.empty() && on_event) {
              on_event(LlmEvent::make_text(text));
            }
          }
        }
        return;
      }

      if (type == "content_block_delta" && document.is_object()) {
        const int index = static_cast<int>(read_integer(document, "index"));
        if (has_value(document, "delta")) {
          const auto& delta = document.at("delta");
          const std::string delta_type = read_string(delta, "type");
          if (delta_type == "text_delta") {
            const std::string text = read_string(delta, "text");
            if (!text.empty() && on_event) {
              on_event(LlmEvent::make_text(text));
            }
          } else if (delta_type == "input_json_delta") {
            tool_calls[index].arguments += read_string(delta, "partial_json");
          }
        }
        return;
      }

      if (type == "content_block_stop" && document.is_object()) {
        const int index = static_cast<int>(read_integer(document, "index"));
        const auto found = tool_calls.find(index);
        if (found != tool_calls.end()) {
          ToolCall call = found->second;
          tool_calls.erase(found);
          if (call.arguments.empty()) {
            call.arguments = "{}";
          }
          if (on_event) {
            on_event(LlmEvent::make_tool_call(call));
          }
        }
        return;
      }

      if (type == "message_delta" && document.is_object()) {
        if (has_value(document, "usage")) {
          apply_usage(document.at("usage"));
        }
        return;
      }

      if (type == "message_stop") {
        flush_tools();
        emit_usage();
        if (!done) {
          done = true;
          if (on_event) {
            on_event(LlmEvent::make_done());
          }
        }
        return;
      }

      if (type == "error" && document.is_object()) {
        saw_error = true;
        const auto& error_node =
            document.contains("error") ? document.at("error") : document;
        error_message = extract_error_message(error_node);
        if (error_message.empty()) {
          error_message = "provider returned an error";
        }
        error_class = read_string(error_node, "type", "provider_error");
        if (on_event) {
          on_event(LlmEvent::make_error(
              sanitize_error(error_message, api_key_), error_class));
        }
        return;
      }
    };

    const SseStreamOutcome outcome = stream_sse(
        http_, http_request, is_cancelled, config_.retry, handle_event);

    StreamResult result;
    result.status = outcome.status;

    if (outcome.status == StreamStatus::Completed && !saw_error) {
      flush_tools();
      emit_usage();
      if (!done) {
        done = true;
        if (on_event) {
          on_event(LlmEvent::make_done());
        }
      }
    }

    result.usage = usage;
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
  static nlohmann::json build_body(const LlmRequest& request) {
    nlohmann::json body;
    body["model"] = request.model;
    body["max_tokens"] = request.max_tokens > 0 ? request.max_tokens : 1024;
    body["stream"] = true;
    if (!request.system.empty()) {
      body["system"] = request.system;
    }

    body["messages"] = to_anthropic_messages(request.messages, CodecOptions{});

    if (!request.tools.empty()) {
      nlohmann::json tools = nlohmann::json::array();
      for (const auto& tool : request.tools) {
        tools.push_back({{"name", tool.name},
                         {"description", tool.description},
                         {"input_schema", tool.parameters}});
      }
      body["tools"] = std::move(tools);
    }

    if (request.temperature > 0.0) {
      body["temperature"] = request.temperature;
    }
    return body;
  }

  ProviderConfig config_;
  platform::IHttpClient& http_;
  std::string api_key_;
};

}  // namespace

std::unique_ptr<ILlmProvider> make_anthropic_provider(
    const ProviderConfig& config, platform::IHttpClient& http,
    std::string api_key) {
  return std::make_unique<AnthropicProvider>(config, http, std::move(api_key));
}

}  // namespace kantoku::llm::detail
