#include "core/supervisor/supervisor_llm.h"

#include <chrono>
#include <thread>
#include <utility>

namespace kantoku::supervisor {
namespace {

bool usage_is_empty(const llm::Usage& usage) {
  return usage.input_tokens == 0 && usage.output_tokens == 0 &&
         usage.cache_read_input_tokens == 0 &&
         usage.cache_creation_input_tokens == 0;
}

}  // namespace

ProviderSupervisorLlm::ProviderSupervisorLlm(
    std::shared_ptr<llm::ILlmProvider> provider, std::string model)
    : provider_(std::move(provider)), model_(std::move(model)) {}

SupervisorResponse ProviderSupervisorLlm::respond(
    const SupervisorPrompt& prompt) {
  SupervisorResponse response;
  if (provider_ == nullptr) {
    response.error = "no LLM provider configured";
    return response;
  }

  llm::LlmRequest request;
  request.model = prompt.model.empty() ? model_ : prompt.model;
  request.system = prompt.system;
  request.messages = prompt.messages;
  request.tools = prompt.tools;
  request.temperature = 0.0;

  const llm::StreamResult stream_result = provider_->stream(
      request,
      [&](const llm::LlmEvent& event) {
        switch (event.type) {
          case llm::LlmEventType::TextDelta:
            response.text += event.text;
            break;
          case llm::LlmEventType::ToolCall:
            response.tool_calls.push_back(event.tool_call);
            break;
          case llm::LlmEventType::Usage:
            response.usage = event.usage;
            break;
          case llm::LlmEventType::Error:
            if (response.error.empty()) {
              response.error = event.error;
            }
            break;
          case llm::LlmEventType::Done:
            break;
        }
      },
      []() { return false; });

  if (stream_result.status == llm::StreamStatus::Failed &&
      response.error.empty()) {
    response.error = stream_result.error.empty()
                         ? "provider stream failed"
                         : stream_result.error;
  }
  if (usage_is_empty(response.usage) && !usage_is_empty(stream_result.usage)) {
    response.usage = stream_result.usage;
  }
  return response;
}

QueueingSupervisorLlm::QueueingSupervisorLlm(
    ISupervisorLlm& inner, SupervisorConcurrency& concurrency,
    std::string provider_key)
    : inner_(inner),
      concurrency_(concurrency),
      provider_key_(std::move(provider_key)) {}

SupervisorResponse QueueingSupervisorLlm::respond(
    const SupervisorPrompt& prompt) {
  const std::uint64_t ticket = concurrency_.acquire_llm(provider_key_);
  while (!concurrency_.llm_limiter().admitted(ticket)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  SupervisorResponse response = inner_.respond(prompt);
  concurrency_.release_llm(ticket);
  return response;
}

}  // namespace kantoku::supervisor
