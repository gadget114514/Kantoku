#include "core/proxy/llm_proxy.h"

#include <cctype>
#include <iostream>
#include <string>
#include <vector>

#include "platform/platform.h"

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::cerr << "FAIL line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

}  // namespace

int main() {
  using namespace kantoku;
  using namespace kantoku::proxy;

  // 1. OpenAI request parsing
  {
    llm::LlmRequest req;
    bool stream = false;
    std::string err;
    const nlohmann::json body = {
        {"model", "gpt-4o-mini"},
        {"stream", true},
        {"temperature", 0.2},
        {"max_tokens", 256},
        {"messages",
         nlohmann::json::array({
             {{"role", "system"}, {"content", "Be concise."}},
             {{"role", "user"}, {"content", "Hi"}},
         })},
    };
    CHECK(parse_openai_chat_request(body, &req, &stream, &err));
    CHECK(stream == true);
    CHECK(req.model == "gpt-4o-mini");
    CHECK(req.system == "Be concise.");
    CHECK(req.max_tokens == 256);
    CHECK(req.messages.size() == 1);
    CHECK(req.messages[0].role == "user");
    CHECK(req.messages[0].content == "Hi");
  }

  // 2. Anthropic request parsing
  {
    llm::LlmRequest req;
    bool stream = false;
    std::string err;
    const nlohmann::json body = {
        {"model", "claude-sonnet-4-5"},
        {"system", "System prompt"},
        {"max_tokens", 128},
        {"messages",
         nlohmann::json::array({
             {{"role", "user"},
              {"content",
               nlohmann::json::array({{{"type", "text"}, {"text", "Hello"}}})}},
         })},
    };
    CHECK(parse_anthropic_messages_request(body, &req, &stream, &err));
    CHECK(!stream);
    CHECK(req.model == "claude-sonnet-4-5");
    CHECK(req.system == "System prompt");
    CHECK(req.messages.size() == 1);
    CHECK(req.messages[0].content == "Hello");
  }

  // 3. Live proxy server with transparent fallback and API mode switching
  ProxyTargetResolver resolver = [](const ProxyConfig&, const std::string&) {
    ProxyTarget primary;
    primary.provider_id = "primary-free";
    primary.model = "model-a";
    primary.provider.kind = llm::ProviderKind::OpenAi;
    primary.provider.base_url = "https://primary.example/v1";

    ProxyTarget backup;
    backup.provider_id = "backup-free";
    backup.model = "model-b";
    backup.provider.kind = llm::ProviderKind::OpenAi;
    backup.provider.base_url = "https://backup.example/v1";

    return std::vector<ProxyTarget>{primary, backup};
  };

  ProxyExecutor executor = [](const ProxyTarget& target,
                              const llm::LlmRequest&,
                              const llm::EventCallback& on_event,
                              const llm::AbortPredicate&) {
    llm::StreamResult res;
    if (target.provider_id == "primary-free") {
      res.status = llm::StreamStatus::Failed;
      res.error = "HTTP 429 rate limit";
      res.error_class = "rate_limited";
      return res;
    }
    on_event(llm::LlmEvent::make_text("hello from "));
    on_event(llm::LlmEvent::make_text("fallback"));
    llm::Usage u;
    u.input_tokens = 10;
    u.output_tokens = 5;
    on_event(llm::LlmEvent::make_usage(u));
    on_event(llm::LlmEvent::make_done());
    res.status = llm::StreamStatus::Completed;
    res.usage = u;
    return res;
  };

  LlmProxyServer server(resolver, executor);
  ProxyConfig cfg;
  cfg.port = 0;  // Ephemeral localhost port for test isolation.
  cfg.api_mode = ProxyApiMode::Both;
  cfg.fallback_free = true;
  server.set_config(cfg);

  std::string start_err;
  CHECK(server.start(&start_err));
  CHECK(server.running());
  const int port = server.bound_port();
  CHECK(port > 0);

  auto http = platform::make_http_client();
  CHECK(http != nullptr);
  const std::string base = "http://127.0.0.1:" + std::to_string(port);

  // /health
  {
    platform::HttpRequest r;
    r.method = "GET";
    r.url = base + "/health";
    const auto resp = http->send(r);
    CHECK(resp.status_code == 200);
    std::string lower_headers = resp.headers;
    for (char& c : lower_headers) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    CHECK(lower_headers.find("access-control-allow-origin") ==
          std::string::npos);
    const auto doc = nlohmann::json::parse(resp.body, nullptr, false);
    CHECK(doc.is_object() && doc.value("running", false));
  }

  // OpenAI non-streaming with transparent fallback
  {
    platform::HttpRequest r;
    r.method = "POST";
    r.url = base + "/v1/chat/completions";
    r.headers = {{"Content-Type", "application/json"}};
    r.body = nlohmann::json({
        {"model", "gpt-4o-mini"},
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "hi"}}})},
    }).dump();
    const auto resp = http->send(r);
    CHECK(resp.status_code == 200);
    const auto doc = nlohmann::json::parse(resp.body, nullptr, false);
    CHECK(doc.is_object());
    CHECK(doc.value("object", std::string()) == "chat.completion");
    CHECK(doc["choices"][0]["message"]["content"] == "hello from fallback");
  }

  // Anthropic non-streaming with transparent fallback
  {
    platform::HttpRequest r;
    r.method = "POST";
    r.url = base + "/v1/messages";
    r.headers = {{"Content-Type", "application/json"}};
    r.body = nlohmann::json({
        {"model", "claude-sonnet-4-5"},
        {"max_tokens", 64},
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "hi"}}})},
    }).dump();
    const auto resp = http->send(r);
    CHECK(resp.status_code == 200);
    const auto doc = nlohmann::json::parse(resp.body, nullptr, false);
    CHECK(doc.is_object());
    CHECK(doc.value("type", std::string()) == "message");
    CHECK(doc["content"][0]["text"] == "hello from fallback");
  }

  // OpenAI streaming SSE
  {
    platform::HttpRequest r;
    r.method = "POST";
    r.url = base + "/v1/chat/completions";
    r.headers = {{"Content-Type", "application/json"}};
    r.body = nlohmann::json({
        {"model", "gpt-4o-mini"},
        {"stream", true},
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "hi"}}})},
    }).dump();
    const auto resp = http->send(r);
    CHECK(resp.status_code == 200);
    CHECK(resp.body.find("chat.completion.chunk") != std::string::npos);
    CHECK(resp.body.find("hello from ") != std::string::npos);
    CHECK(resp.body.find("data: [DONE]") != std::string::npos);
  }

  // API mode switching: OpenAI-only disables /v1/messages
  cfg.api_mode = ProxyApiMode::OpenAi;
  server.set_config(cfg);
  {
    platform::HttpRequest r;
    r.method = "POST";
    r.url = base + "/v1/messages";
    r.headers = {{"Content-Type", "application/json"}};
    r.body = R"({"model":"m","messages":[{"role":"user","content":"hi"}]})";
    const auto resp = http->send(r);
    CHECK(resp.status_code == 404);
  }

  // API mode switching: Anthropic-only disables /v1/chat/completions
  cfg.api_mode = ProxyApiMode::Anthropic;
  server.set_config(cfg);
  {
    platform::HttpRequest r;
    r.method = "POST";
    r.url = base + "/v1/chat/completions";
    r.headers = {{"Content-Type", "application/json"}};
    r.body = R"({"model":"m","messages":[{"role":"user","content":"hi"}]})";
    const auto resp = http->send(r);
    CHECK(resp.status_code == 404);
  }

  const auto stats = server.stats();
  CHECK(stats.requests_total == 3);
  CHECK(stats.requests_succeeded == 3);
  CHECK(stats.fallbacks_triggered == 3);
  CHECK(stats.last_provider == "backup-free");

  server.stop();
  CHECK(!server.running());

  return g_failures == 0 ? 0 : 1;
}
