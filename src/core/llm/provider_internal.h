#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "core/llm/provider.h"
#include "core/llm/sse.h"

namespace kantoku::llm::detail {

std::string join_url(std::string_view base, std::string_view path);
bool is_retryable_status(int status_code);
int retry_delay_ms(const RetryOptions& options, int attempt_index);
void sleep_for_retry(const RetryOptions& options, int delay_ms);
std::string format_http_error(const platform::HttpRequest& request,
                              const platform::HttpResponse& response,
                              std::string_view fallback_body = {});

struct SseStreamOutcome {
  StreamStatus status = StreamStatus::Failed;
  std::string error;
};

SseStreamOutcome stream_sse(platform::IHttpClient& http,
                            const platform::HttpRequest& request,
                            const AbortPredicate& is_cancelled,
                            const RetryOptions& retry,
                            const std::function<void(const SseEvent&)>& on_event);

nlohmann::json parse_json_or_null(std::string_view text);
std::string extract_error_message(const nlohmann::json& error_node);

std::unique_ptr<ILlmProvider> make_openai_provider(const ProviderConfig& config,
                                                   platform::IHttpClient& http,
                                                   std::string api_key);
std::unique_ptr<ILlmProvider> make_anthropic_provider(
    const ProviderConfig& config, platform::IHttpClient& http,
    std::string api_key);

}  // namespace kantoku::llm::detail
