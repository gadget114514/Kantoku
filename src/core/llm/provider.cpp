#include "core/llm/provider.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "core/exec/text.h"
#include "core/llm/provider_internal.h"
#include "core/secrets/key_store.h"

namespace kantoku::llm {

LlmEvent LlmEvent::make_text(std::string delta) {
  LlmEvent event;
  event.type = LlmEventType::TextDelta;
  event.text = std::move(delta);
  return event;
}

LlmEvent LlmEvent::make_tool_call(ToolCall call) {
  LlmEvent event;
  event.type = LlmEventType::ToolCall;
  event.tool_call = std::move(call);
  return event;
}

LlmEvent LlmEvent::make_usage(Usage usage) {
  LlmEvent event;
  event.type = LlmEventType::Usage;
  event.usage = usage;
  return event;
}

LlmEvent LlmEvent::make_error(std::string message, std::string error_class) {
  LlmEvent event;
  event.type = LlmEventType::Error;
  event.error = std::move(message);
  event.error_class = std::move(error_class);
  return event;
}

LlmEvent LlmEvent::make_done() {
  LlmEvent event;
  event.type = LlmEventType::Done;
  return event;
}

ApiKeyResolution resolve_api_key(std::string_view spec) {
  ApiKeyResolution resolution;
  if (spec.empty()) {
    resolution.configured = false;
    return resolution;
  }

  const bool env_ref = spec.rfind("env:", 0) == 0;
  const bool cred_ref = spec.rfind("cred:", 0) == 0;
  const bool key_ref = spec.rfind("key:", 0) == 0;
  const bool opencode_ref =
      spec == "opencode" || spec.rfind("opencode:", 0) == 0;
  const bool variable_ref =
      spec.size() >= 4 && spec.substr(0, 2) == "${" && spec.back() == '}';
  if (!env_ref && !cred_ref && !key_ref && !opencode_ref && !variable_ref) {
    resolution.ok = false;
    resolution.error =
        "API key must be referenced as env:NAME, cred:NAME, key:PROVIDER, "
        "opencode[:PROVIDER], or ${NAME}; plaintext keys are not allowed";
    return resolution;
  }

  const auto resolved = secrets::resolve_secret_spec(spec);
  if (!resolved.has_value() || resolved->empty()) {
    resolution.ok = false;
    resolution.error = "API key reference could not be resolved";
    return resolution;
  }

  resolution.configured = true;
  resolution.key = *resolved;
  return resolution;
}

std::string sanitize_error(std::string_view text, std::string_view secret) {
  std::vector<std::string> secrets;
  if (!secret.empty()) {
    secrets.emplace_back(secret);
  }
  return platform::redact_secrets(text, secrets);
}

std::string resolve_header_template(std::string_view value,
                                    std::string_view session_id,
                                    std::string_view fallback) {
  static constexpr std::string_view kSessionPlaceholder = "{session_id}";
  const std::string_view replacement =
      session_id.empty() ? fallback : session_id;
  std::string resolved;
  resolved.reserve(value.size() + replacement.size());
  std::size_t start = 0;
  while (true) {
    const std::size_t found = value.find(kSessionPlaceholder, start);
    if (found == std::string_view::npos) {
      resolved.append(value.substr(start));
      break;
    }
    resolved.append(value.substr(start, found - start));
    resolved.append(replacement);
    start = found + kSessionPlaceholder.size();
  }
  return resolved;
}

std::unique_ptr<ILlmProvider> make_provider(const ProviderConfig& config,
                                            platform::IHttpClient& http) {
  const ApiKeyResolution key = resolve_api_key(config.api_key_spec);
  if (!key.ok) {
    return nullptr;
  }
  if (config.kind == ProviderKind::Anthropic) {
    return detail::make_anthropic_provider(config, http, key.key);
  }
  return detail::make_openai_provider(config, http, key.key);
}

namespace detail {
namespace {

std::string trim_trailing_slashes(std::string value) {
  while (!value.empty() && value.back() == '/') {
    value.pop_back();
  }
  return value;
}

}  // namespace

std::string join_url(std::string_view base, std::string_view path) {
  std::string result = trim_trailing_slashes(std::string(base));
  if (path.empty()) {
    return result;
  }
  if (path.front() != '/') {
    result.push_back('/');
  }
  result.append(path);
  return result;
}

bool is_retryable_status(int status_code) {
  switch (status_code) {
    case 408:
    case 425:
    case 429:
    case 500:
    case 502:
    case 503:
    case 504:
      return true;
    default:
      return false;
  }
}

int retry_delay_ms(const RetryOptions& options, int attempt_index) {
  double delay = static_cast<double>(std::max(0, options.initial_delay_ms));
  for (int i = 0; i < attempt_index; ++i) {
    delay *= options.multiplier > 0.0 ? options.multiplier : 2.0;
  }
  const int capped = options.max_delay_ms > 0
                         ? options.max_delay_ms
                         : static_cast<int>(delay);
  return std::min(static_cast<int>(delay), capped);
}

void sleep_for_retry(const RetryOptions& options, int delay_ms) {
  if (options.sleeper) {
    options.sleeper(delay_ms);
    return;
  }
  if (delay_ms > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
  }
}

std::string format_http_error(const platform::HttpRequest& request,
                              const platform::HttpResponse& response,
                              std::string_view fallback_body) {
  const std::string target =
      request.url.empty()
          ? std::string{}
          : (request.method.empty() ? request.url
                                    : request.method + " " + request.url);
  if (!response.error.empty()) {
    return target.empty() ? response.error : target + ": " + response.error;
  }
  std::string error = "HTTP " + std::to_string(response.status_code);
  if (!target.empty()) {
    error += " (" + target + ")";
  }
  const std::string_view body_source =
      !response.body.empty() ? std::string_view(response.body) : fallback_body;
  if (!body_source.empty()) {
    std::string snippet = exec::truncate_utf8_head(body_source, 400);
    for (char& ch : snippet) {
      if (ch == '\r' || ch == '\n') {
        ch = ' ';
      }
    }
    error += ": " + snippet;
  }
  return error;
}

SseStreamOutcome stream_sse(
    platform::IHttpClient& http, const platform::HttpRequest& request,
    const AbortPredicate& is_cancelled, const RetryOptions& retry,
    const std::function<void(const SseEvent&)>& on_event) {
  const int max_attempts = std::max(1, retry.max_attempts);

  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (is_cancelled && is_cancelled()) {
      return {StreamStatus::Canceled, {}};
    }

    SseParser parser;
    bool emitted = false;
    std::string raw_preview;

    platform::HttpResponse response = http.send_stream(
        request,
        [&](std::string_view chunk) {
          if (is_cancelled && is_cancelled()) {
            return;
          }
          if (raw_preview.size() < 512 && !chunk.empty()) {
            const size_t take =
                std::min(chunk.size(), size_t{512} - raw_preview.size());
            raw_preview.append(chunk.data(), take);
          }
          parser.feed(chunk, [&](const SseEvent& event) {
            emitted = true;
            on_event(event);
          });
        },
        is_cancelled);

    if (response.canceled || (is_cancelled && is_cancelled())) {
      return {StreamStatus::Canceled, {}};
    }

    if (response.error.empty() && response.status_code >= 200 &&
        response.status_code < 300) {
      parser.finish([&](const SseEvent& event) {
        emitted = true;
        on_event(event);
      });
      return {StreamStatus::Completed, {}};
    }

    const std::string error =
        format_http_error(request, response, raw_preview);

    const bool retryable =
        response.error.empty()
            ? is_retryable_status(response.status_code)
            : true;
    if (emitted || !retryable || attempt + 1 >= max_attempts) {
      return {StreamStatus::Failed, error};
    }

    sleep_for_retry(retry, retry_delay_ms(retry, attempt));
  }

  return {StreamStatus::Failed, "request failed after retries"};
}

nlohmann::json parse_json_or_null(std::string_view text) {
  if (text.empty()) {
    return nlohmann::json();
  }
  try {
    return nlohmann::json::parse(text.begin(), text.end());
  } catch (const nlohmann::json::exception&) {
    return nlohmann::json();
  }
}

std::string extract_error_message(const nlohmann::json& error_node) {
  if (error_node.is_string()) {
    return error_node.get<std::string>();
  }
  if (!error_node.is_object()) {
    return {};
  }
  if (error_node.contains("message") && error_node.at("message").is_string()) {
    return error_node.at("message").get<std::string>();
  }
  if (error_node.contains("error")) {
    return extract_error_message(error_node.at("error"));
  }
  return {};
}

}  // namespace detail

}  // namespace kantoku::llm
