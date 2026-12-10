#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/model_catalog.h"
#include "core/llm/provider.h"
#include "core/llm/sse.h"
#include "test_support.h"

namespace {

using kantoku::llm::AbortPredicate;
using kantoku::llm::EventCallback;
using kantoku::llm::LlmEvent;
using kantoku::llm::LlmEventType;
using kantoku::llm::LlmRequest;
using kantoku::llm::ProviderConfig;
using kantoku::llm::ProviderKind;
using kantoku::llm::StreamStatus;
using kantoku::llm::ToolCall;
using kantoku::llm::Usage;
using kantoku::platform::HttpRequest;
using kantoku::platform::HttpResponse;

struct ScriptedAttempt {
  int status = 200;
  std::string error;
  std::string body;
};

class ScriptedHttpClient final : public kantoku::platform::IHttpClient {
 public:
  std::vector<ScriptedAttempt> attempts;
  std::size_t chunk_size = 7;
  int send_calls = 0;
  HttpRequest last_request;

  HttpResponse send(const HttpRequest& request) override {
    last_request = request;
    const ScriptedAttempt& attempt = next_attempt();
    HttpResponse response;
    response.status_code = attempt.status;
    response.error = attempt.error;
    response.body = attempt.body;
    return response;
  }

  HttpResponse send_stream(const HttpRequest& request,
                           const kantoku::platform::StreamCallback& on_chunk,
                           const AbortPredicate& is_cancelled) override {
    last_request = request;
    const ScriptedAttempt& attempt = next_attempt();
    HttpResponse response;
    response.status_code = attempt.status;
    response.error = attempt.error;
    if (!response.error.empty() || response.status_code < 200 ||
        response.status_code >= 300) {
      return response;
    }
    for (std::size_t offset = 0; offset < attempt.body.size();
         offset += chunk_size) {
      if (is_cancelled && is_cancelled()) {
        response.canceled = true;
        return response;
      }
      on_chunk(std::string_view(attempt.body).substr(
          offset, std::min(chunk_size, attempt.body.size() - offset)));
    }
    return response;
  }

 private:
  const ScriptedAttempt& next_attempt() {
    if (attempts.empty()) {
      static const ScriptedAttempt empty;
      return empty;
    }
    const std::size_t index =
        std::min<std::size_t>(static_cast<std::size_t>(send_calls),
                              attempts.size() - 1);
    ++send_calls;
    return attempts[index];
  }
};

std::string data_event(const nlohmann::json& payload) {
  return "data: " + payload.dump() + "\n\n";
}

std::string named_event(const std::string& name,
                        const nlohmann::json& payload) {
  return "event: " + name + "\ndata: " + payload.dump() + "\n\n";
}

ProviderConfig base_config(ProviderKind kind) {
  ProviderConfig config;
  config.kind = kind;
  config.base_url = kind == ProviderKind::Anthropic
                        ? "https://anthropic.test/v1"
                        : "https://openai.test/v1";
  config.retry.max_attempts = 2;
  config.retry.initial_delay_ms = 1;
  config.retry.sleeper = [](int) {};
  return config;
}

LlmRequest basic_request() {
  LlmRequest request;
  request.model = "test-model";
  request.system = "You are a test.";
  request.messages.push_back({"user", "hello", {}, {}});
  return request;
}

struct Collected {
  std::string text;
  std::vector<ToolCall> calls;
  Usage usage;
  int done = 0;
  int errors = 0;
  std::string error_message;

  EventCallback callback() {
    return [this](const LlmEvent& event) {
      switch (event.type) {
        case LlmEventType::TextDelta:
          text += event.text;
          break;
        case LlmEventType::ToolCall:
          calls.push_back(event.tool_call);
          break;
        case LlmEventType::Usage:
          usage = event.usage;
          break;
        case LlmEventType::Error:
          ++errors;
          error_message = event.error;
          break;
        case LlmEventType::Done:
          ++done;
          break;
      }
    };
  }
};

void test_sse_parser() {
  std::vector<kantoku::llm::SseEvent> events;
  auto handler = [&events](const kantoku::llm::SseEvent& event) {
    events.push_back(event);
  };

  kantoku::llm::SseParser parser;
  parser.feed("event: message\ndata: hel", handler);
  parser.feed("lo\n\n", handler);
  parser.finish(handler);

  CHECK_EQ(events.size(), std::size_t{1});
  if (!events.empty()) {
    CHECK_EQ(events[0].event, std::string("message"));
    CHECK_EQ(events[0].data, std::string("hello"));
  }

  events.clear();
  parser.reset();
  parser.feed(": comment\r\ndata: one\r\ndata: two\r\n\r\n", handler);
  parser.finish(handler);
  CHECK_EQ(events.size(), std::size_t{1});
  if (!events.empty()) {
    CHECK_EQ(events[0].data, std::string("one\ntwo"));
  }

  events.clear();
  parser.reset();
  parser.feed("\xEF\xBB\xBF" "data: bom\n\n", handler);
  parser.finish(handler);
  CHECK_EQ(events.size(), std::size_t{1});
  if (!events.empty()) {
    CHECK_EQ(events[0].data, std::string("bom"));
  }
}

void test_openai_stream() {
  ScriptedHttpClient http;
  ScriptedAttempt attempt;

  nlohmann::json first;
  first["choices"] = nlohmann::json::array();
  first["choices"].push_back({{"delta", {{"content", "Hel"}}}});
  attempt.body += data_event(first);

  nlohmann::json second;
  second["choices"] = nlohmann::json::array();
  second["choices"].push_back({{"delta", {{"content", "lo"}}}});
  attempt.body += data_event(second);

  nlohmann::json tool_call;
  tool_call["index"] = 0;
  tool_call["id"] = "call_1";
  tool_call["function"] = {{"name", "lookup"}, {"arguments", "{\"q\":"}};

  nlohmann::json tool_start;
  tool_start["choices"] = nlohmann::json::array();
  tool_start["choices"].push_back(
      {{"delta", {{"tool_calls", nlohmann::json::array({tool_call})}}}});
  attempt.body += data_event(tool_start);

  nlohmann::json tool_args;
  tool_args["choices"] = nlohmann::json::array();
  nlohmann::json tool_args_delta;
  tool_args_delta["index"] = 0;
  tool_args_delta["function"] = {{"arguments", "\"tokyo\"}"}};
  tool_args["choices"].push_back(
      {{"delta", {{"tool_calls", nlohmann::json::array({tool_args_delta})}}},
       {"finish_reason", "tool_calls"}});
  attempt.body += data_event(tool_args);

  nlohmann::json usage;
  usage["choices"] = nlohmann::json::array();
  usage["usage"] = {{"prompt_tokens", 10},
                    {"completion_tokens", 5},
                    {"prompt_tokens_details", {{"cached_tokens", 4}}}};
  attempt.body += data_event(usage);
  attempt.body += "data: [DONE]\n\n";

  http.attempts = {attempt};

  const ProviderConfig config = base_config(ProviderKind::OpenAi);
  auto provider = kantoku::llm::make_provider(config, http);
  CHECK(provider != nullptr);
  if (!provider) {
    return;
  }

  Collected collected;
  const auto result =
      provider->stream(basic_request(), collected.callback(), {});
  CHECK(result.status == StreamStatus::Completed);
  CHECK_EQ(collected.text, std::string("Hello"));
  CHECK_EQ(collected.calls.size(), std::size_t{1});
  if (!collected.calls.empty()) {
    CHECK_EQ(collected.calls[0].id, std::string("call_1"));
    CHECK_EQ(collected.calls[0].name, std::string("lookup"));
    CHECK_EQ(collected.calls[0].arguments, std::string("{\"q\":\"tokyo\"}"));
  }
  CHECK_EQ(collected.usage.cache_read_input_tokens, 4LL);
  CHECK_EQ(result.usage.input_tokens, 10LL);
  CHECK_EQ(collected.done, 1);
  CHECK(http.last_request.url.find("/chat/completions") != std::string::npos);
  CHECK(http.last_request.body.find("\"stream\":true") != std::string::npos);
}

void test_anthropic_stream() {
  ScriptedHttpClient http;
  ScriptedAttempt attempt;

  nlohmann::json start;
  start["type"] = "message_start";
  start["message"] = {
      {"usage",
       {{"input_tokens", 12},
        {"cache_read_input_tokens", 8},
        {"cache_creation_input_tokens", 3}}}};
  attempt.body += named_event("message_start", start);

  nlohmann::json text_start;
  text_start["type"] = "content_block_start";
  text_start["index"] = 0;
  text_start["content_block"] = {{"type", "text"}, {"text", ""}};
  attempt.body += named_event("content_block_start", text_start);

  nlohmann::json text_delta;
  text_delta["type"] = "content_block_delta";
  text_delta["index"] = 0;
  text_delta["delta"] = {{"type", "text_delta"}, {"text", "Hi"}};
  attempt.body += named_event("content_block_delta", text_delta);

  nlohmann::json text_stop;
  text_stop["type"] = "content_block_stop";
  text_stop["index"] = 0;
  attempt.body += named_event("content_block_stop", text_stop);

  nlohmann::json tool_start;
  tool_start["type"] = "content_block_start";
  tool_start["index"] = 1;
  tool_start["content_block"] = {
      {"type", "tool_use"}, {"id", "toolu_1"}, {"name", "search"}};
  attempt.body += named_event("content_block_start", tool_start);

  nlohmann::json tool_delta_one;
  tool_delta_one["type"] = "content_block_delta";
  tool_delta_one["index"] = 1;
  tool_delta_one["delta"] = {{"type", "input_json_delta"},
                             {"partial_json", "{\"q\":"}};
  attempt.body += named_event("content_block_delta", tool_delta_one);

  nlohmann::json tool_delta_two;
  tool_delta_two["type"] = "content_block_delta";
  tool_delta_two["index"] = 1;
  tool_delta_two["delta"] = {{"type", "input_json_delta"},
                             {"partial_json", "\"x\"}"}};
  attempt.body += named_event("content_block_delta", tool_delta_two);

  nlohmann::json tool_stop;
  tool_stop["type"] = "content_block_stop";
  tool_stop["index"] = 1;
  attempt.body += named_event("content_block_stop", tool_stop);

  nlohmann::json delta;
  delta["type"] = "message_delta";
  delta["usage"] = {{"output_tokens", 7}};
  attempt.body += named_event("message_delta", delta);

  nlohmann::json stop;
  stop["type"] = "message_stop";
  attempt.body += named_event("message_stop", stop);

  http.attempts = {attempt};

  const ProviderConfig config = base_config(ProviderKind::Anthropic);
  auto provider = kantoku::llm::make_provider(config, http);
  CHECK(provider != nullptr);
  if (!provider) {
    return;
  }

  Collected collected;
  const auto result =
      provider->stream(basic_request(), collected.callback(), {});
  CHECK(result.status == StreamStatus::Completed);
  CHECK_EQ(collected.text, std::string("Hi"));
  CHECK_EQ(collected.calls.size(), std::size_t{1});
  if (!collected.calls.empty()) {
    CHECK_EQ(collected.calls[0].id, std::string("toolu_1"));
    CHECK_EQ(collected.calls[0].name, std::string("search"));
    CHECK_EQ(collected.calls[0].arguments, std::string("{\"q\":\"x\"}"));
  }
  CHECK_EQ(collected.usage.input_tokens, 12LL);
  CHECK_EQ(collected.usage.output_tokens, 7LL);
  CHECK_EQ(collected.usage.cache_read_input_tokens, 8LL);
  CHECK_EQ(collected.usage.cache_creation_input_tokens, 3LL);
  CHECK_EQ(collected.done, 1);
  CHECK(http.last_request.url.find("/messages") != std::string::npos);
}

void test_cancellation() {
  ScriptedHttpClient http;
  http.chunk_size = 3;

  nlohmann::json first;
  first["choices"] = nlohmann::json::array();
  first["choices"].push_back({{"delta", {{"content", "first"}}}});

  std::string body = data_event(first);
  body += ": padding padding padding padding\n";
  body += ": padding padding padding padding\n";

  nlohmann::json second;
  second["choices"] = nlohmann::json::array();
  second["choices"].push_back({{"delta", {{"content", "second"}}}});
  body += data_event(second);

  http.attempts = {{200, {}, body}};

  const ProviderConfig config = base_config(ProviderKind::OpenAi);
  auto provider = kantoku::llm::make_provider(config, http);
  CHECK(provider != nullptr);
  if (!provider) {
    return;
  }

  bool cancelled = false;
  Collected collected;
  EventCallback callback = [&](const LlmEvent& event) {
    collected.callback()(event);
    if (event.type == LlmEventType::TextDelta) {
      cancelled = true;
    }
  };

  const auto result = provider->stream(
      basic_request(), callback, [&cancelled]() { return cancelled; });
  CHECK(result.status == StreamStatus::Canceled);
  CHECK_EQ(collected.done, 0);
  CHECK(collected.text.find("second") == std::string::npos);
}

void test_retry() {
  ScriptedHttpClient http;

  nlohmann::json text;
  text["choices"] = nlohmann::json::array();
  text["choices"].push_back({{"delta", {{"content", "ok"}}}});
  const std::string body = data_event(text) + "data: [DONE]\n\n";

  http.attempts = {{503, {}, {}}, {200, {}, body}};

  ProviderConfig config = base_config(ProviderKind::OpenAi);
  config.retry.max_attempts = 3;
  std::vector<int> sleeps;
  config.retry.sleeper = [&sleeps](int delay) { sleeps.push_back(delay); };

  auto provider = kantoku::llm::make_provider(config, http);
  CHECK(provider != nullptr);
  if (!provider) {
    return;
  }

  Collected collected;
  const auto result =
      provider->stream(basic_request(), collected.callback(), {});
  CHECK(result.status == StreamStatus::Completed);
  CHECK_EQ(http.send_calls, 2);
  CHECK_EQ(collected.text, std::string("ok"));
  CHECK_EQ(sleeps.size(), std::size_t{1});
}

void test_model_priority() {
  kantoku::llm::ModelPriority priority;
  priority.cli_model = "cli-model";
  priority.session_model = "session-model";
  priority.config_model = "config-model";
  priority.default_model = "default-model";

  auto choice = kantoku::llm::resolve_model_priority(priority);
  CHECK_EQ(choice.model, std::string("cli-model"));
  CHECK_EQ(choice.source, std::string("cli"));

  priority.cli_model.clear();
  choice = kantoku::llm::resolve_model_priority(priority);
  CHECK_EQ(choice.model, std::string("session-model"));
  CHECK_EQ(choice.source, std::string("session"));

  priority.session_model.clear();
  choice = kantoku::llm::resolve_model_priority(priority);
  CHECK_EQ(choice.model, std::string("config-model"));

  priority.config_model.clear();
  choice = kantoku::llm::resolve_model_priority(priority);
  CHECK_EQ(choice.model, std::string("default-model"));
}

void test_model_validation() {
  const std::vector<std::string> available = {"gpt-4o", "gpt-4o-mini",
                                              "o3-mini"};

  kantoku::llm::ModelPriority priority;
  priority.cli_model = "gpt-4o";
  priority.config_model = "does-not-exist";
  priority.session_model = "also-missing";
  auto validation =
      kantoku::llm::validate_startup_model(priority, available);
  CHECK(validation.ok);
  CHECK_EQ(validation.model, std::string("gpt-4o"));
  CHECK_EQ(validation.source, std::string("cli"));

  priority.cli_model = "gpt-4.1";
  validation = kantoku::llm::validate_startup_model(priority, available);
  CHECK(!validation.ok);
  CHECK_EQ(validation.model, std::string("gpt-4.1"));
  CHECK(!validation.candidates.empty());
  CHECK(validation.error.find("candidates") != std::string::npos);

  priority = {};
  priority.default_model = "missing-default";
  validation = kantoku::llm::validate_startup_model(priority, available);
  CHECK(!validation.ok);
  CHECK_EQ(validation.source, std::string("default"));
  CHECK(!validation.candidates.empty());
}

void test_model_list_fetch() {
  ScriptedHttpClient http;
  nlohmann::json payload;
  payload["data"] = nlohmann::json::array(
      {{{"id", "model-a"}}, {{"id", "model-b"}}});
  http.attempts = {{200, {}, payload.dump()}};

  const ProviderConfig config = base_config(ProviderKind::OpenAi);
  const auto result = kantoku::llm::fetch_models(config.kind, config, http);
  CHECK(result.ok);
  CHECK_EQ(result.models.size(), std::size_t{2});
  if (result.models.size() == 2) {
    CHECK_EQ(result.models[0], std::string("model-a"));
    CHECK_EQ(result.models[1], std::string("model-b"));
  }
  CHECK(http.last_request.url.find("/models") != std::string::npos);
}

void test_api_keys() {
  kantoku_test::set_env("KANTOKU_LLM_TEST_KEY", "sk-test-value-1234567890");

  auto resolved = kantoku::llm::resolve_api_key("env:KANTOKU_LLM_TEST_KEY");
  CHECK(resolved.ok);
  CHECK(resolved.configured);
  CHECK_EQ(resolved.key, std::string("sk-test-value-1234567890"));

  const auto plaintext =
      kantoku::llm::resolve_api_key("sk-plaintext-value-1234567890");
  CHECK(!plaintext.ok);
  CHECK(plaintext.error.find("sk-plaintext-value-1234567890") ==
        std::string::npos);

  const auto missing =
      kantoku::llm::resolve_api_key("env:KANTOKU_LLM_TEST_KEY_MISSING");
  CHECK(!missing.ok);

  const std::string sanitized = kantoku::llm::sanitize_error(
      "failed with sk-test-value-1234567890", "sk-test-value-1234567890");
  CHECK(sanitized.find("sk-test-value-1234567890") == std::string::npos);
  CHECK(sanitized.find("[REDACTED]") != std::string::npos);

  kantoku_test::set_env("KANTOKU_LLM_TEST_KEY", "");
}

void test_opencode_api_key_and_model_prefix() {
  kantoku_test::set_env("OPENCODE_API_KEY", "oc-test-key-9876543210");

  const auto resolved = kantoku::llm::resolve_api_key("opencode:opencode");
  CHECK(resolved.ok);
  CHECK(resolved.configured);
  CHECK_EQ(resolved.key, std::string("oc-test-key-9876543210"));

  ScriptedHttpClient http;
  ScriptedAttempt attempt;
  attempt.status = 200;
  attempt.body = "data: [DONE]\n\n";
  http.attempts = {attempt};

  kantoku::llm::ProviderConfig config;
  config.kind = kantoku::llm::ProviderKind::OpenAi;
  config.base_url = "https://opencode.ai/zen/v1";
  config.api_key_spec = "opencode:opencode";

  auto provider = kantoku::llm::make_provider(config, http);
  CHECK(provider != nullptr);

  kantoku::llm::LlmRequest request;
  request.model = "opencode/subq-savant-1.4-free";
  request.messages.push_back({"user", "hi", "", ""});
  const auto result = provider->stream(request, nullptr, nullptr);
  CHECK(result.status == kantoku::llm::StreamStatus::Completed);
  CHECK(http.last_request.url == "https://opencode.ai/zen/v1/chat/completions");
  const auto sent_body = nlohmann::json::parse(http.last_request.body);
  CHECK_EQ(sent_body.at("model").get<std::string>(),
           std::string("subq-savant-1.4-free"));

  kantoku_test::set_env("OPENCODE_API_KEY", "");
}

}  // namespace

int run_llm_tests() {
  test_sse_parser();
  test_openai_stream();
  test_anthropic_stream();
  test_cancellation();
  test_retry();
  test_model_priority();
  test_model_validation();
  test_model_list_fetch();
  test_api_keys();
  test_opencode_api_key_and_model_prefix();
  return kantoku_test::failures();
}

#ifdef KANTOKU_LLM_TEST_STANDALONE
int main() {
  const int failures = run_llm_tests();
  if (failures != 0) {
    std::cerr << failures << " llm test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku llm tests passed\n";
  return 0;
}
#endif
