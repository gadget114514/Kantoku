#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/mcp/mcp_transport.h"

namespace kantoku::platform {
class IHttpClient;
struct HttpResponse;
}

namespace kantoku::mcp {

struct HttpMcpTransportOptions {
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  int request_timeout_ms = 120000;
};

// MCP Streamable HTTP transport. Requests are POSTed as JSON-RPC messages and
// responses may be plain JSON or an SSE stream. The Mcp-Session-Id returned by
// the server is echoed on subsequent requests.
class HttpMcpTransport final : public IMcpTransport {
 public:
  HttpMcpTransport(HttpMcpTransportOptions options,
                   std::unique_ptr<platform::IHttpClient> http);
  ~HttpMcpTransport() override;

  bool start(std::string* error) override;
  bool send(const nlohmann::json& message, std::string* error) override;
  ReceiveResult receive(int timeout_ms) override;
  void close() override;
  bool alive() const override;

  std::string session_id() const;

 private:
  void worker_loop();
  void perform_request(const nlohmann::json& message);
  void handle_body(std::string_view body, std::string_view content_type);
  void update_session_id(std::string_view headers);

  HttpMcpTransportOptions options_;
  std::unique_ptr<platform::IHttpClient> http_;
  MessageQueue incoming_;
  std::deque<nlohmann::json> outgoing_;
  std::thread worker_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  bool stopping_ = false;
  std::string session_id_;
};

}  // namespace kantoku::mcp
