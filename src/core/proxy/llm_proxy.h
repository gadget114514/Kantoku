#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::proxy {

enum class ProxyApiMode { Both, OpenAi, Anthropic };

std::string proxy_api_mode_to_string(ProxyApiMode mode);
ProxyApiMode parse_proxy_api_mode(std::string_view text);

struct ProxyConfig {
  bool enabled = false;
  int port = 18080;
  ProxyApiMode api_mode = ProxyApiMode::Both;
  std::string primary_provider;
  std::string primary_model;
  bool fallback_free = true;

  nlohmann::json to_json() const;
  static ProxyConfig from_json(const nlohmann::json& value);
};

struct ProxyTarget {
  std::string provider_id;
  std::string model;
  llm::ProviderConfig provider;
};

struct ProxyStats {
  std::uint64_t requests_total = 0;
  std::uint64_t requests_succeeded = 0;
  std::uint64_t requests_failed = 0;
  std::uint64_t fallbacks_triggered = 0;
  std::string last_provider;
  std::string last_model;
  std::string last_error;

  nlohmann::json to_json() const;
};

// Resolves the ordered list of target providers/models to try for a request.
using ProxyTargetResolver =
    std::function<std::vector<ProxyTarget>(const ProxyConfig& config,
                                           const std::string& requested_model)>;

// Executes one LLM stream against a resolved target. Defaults to
// llm::make_provider + platform::make_http_client; tests can override it.
using ProxyExecutor = std::function<llm::StreamResult(
    const ProxyTarget& target, const llm::LlmRequest& request,
    const llm::EventCallback& on_event,
    const llm::AbortPredicate& is_cancelled)>;

// Pure conversion helpers (exposed for unit tests).
bool parse_openai_chat_request(const nlohmann::json& body,
                               llm::LlmRequest* out_request,
                               bool* out_stream,
                               std::string* out_error);

bool parse_anthropic_messages_request(const nlohmann::json& body,
                                      llm::LlmRequest* out_request,
                                      bool* out_stream,
                                      std::string* out_error);

nlohmann::json format_openai_chat_response(
    const std::string& id, const std::string& model,
    const std::string& text, const std::vector<llm::ToolCall>& tool_calls,
    const llm::Usage& usage);

nlohmann::json format_anthropic_message_response(
    const std::string& id, const std::string& model,
    const std::string& text, const std::vector<llm::ToolCall>& tool_calls,
    const llm::Usage& usage);

// Localhost-only (127.0.0.1) HTTP LLM proxy server.
// Accepts OpenAI (/v1/chat/completions, /v1/models) and/or Anthropic
// (/v1/messages) requests, routes to the configured primary provider, and
// transparently falls back to other usable free providers on pre-output errors.
class LlmProxyServer {
 public:
  LlmProxyServer(ProxyTargetResolver resolver, ProxyExecutor executor = {});
  ~LlmProxyServer();

  LlmProxyServer(const LlmProxyServer&) = delete;
  LlmProxyServer& operator=(const LlmProxyServer&) = delete;

  bool start(std::string* error = nullptr);
  void stop();

  bool running() const;
  int bound_port() const;

  void set_config(const ProxyConfig& config);
  ProxyConfig config() const;
  ProxyStats stats() const;
  nlohmann::json status_json() const;

 private:
  void accept_loop();
  void handle_client(std::uintptr_t client_socket);

  ProxyTargetResolver resolver_;
  ProxyExecutor executor_;

  mutable std::mutex mutex_;
  ProxyConfig config_;
  ProxyStats stats_;

  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<int> bound_port_{0};
  std::uintptr_t listen_socket_ = static_cast<std::uintptr_t>(-1);
  std::thread accept_thread_;

  // Tracks detached client handlers so stop()/the destructor cannot return
  // while a handler still touches this object, and so shutdown can interrupt
  // blocking recv/send calls.
  std::mutex clients_mutex_;
  std::condition_variable clients_cv_;
  std::set<std::uintptr_t> client_sockets_;
  std::size_t active_clients_ = 0;
};

}  // namespace kantoku::proxy
