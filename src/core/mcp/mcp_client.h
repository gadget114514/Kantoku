#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/mcp/mcp_transport.h"
#include "core/mcp/mcp_types.h"

namespace kantoku::mcp {

struct McpClientOptions {
  std::string server_name;
  std::string protocol_version = "2024-11-05";
  std::string client_name = "kantoku";
  std::string client_version = "0.1.0";
  std::int64_t default_timeout_ms = kDefaultToolTimeoutMs;
  int max_retries = 1;
  int reconnect_backoff_ms = 50;
};

struct McpRequestOptions {
  std::int64_t timeout_ms = 0;  // 0 = client default
  std::function<bool()> is_cancelled;
  std::function<void(const nlohmann::json&)> on_progress;
};

// JSON-RPC MCP client. A single client keeps one transport (and therefore one
// stdio child process) alive across requests and sessions.
class McpClient {
 public:
  using TransportFactory = std::function<std::unique_ptr<IMcpTransport>()>;

  McpClient(McpClientOptions options, TransportFactory transport_factory);
  ~McpClient();

  McpClient(const McpClient&) = delete;
  McpClient& operator=(const McpClient&) = delete;

  bool connect(std::string* error = nullptr);
  void close();
  bool connected() const;

  bool list_tools(std::vector<McpToolInfo>* tools, bool refresh,
                  const McpRequestOptions& options, McpError* error);
  bool call_tool(std::string_view name, const nlohmann::json& arguments,
                 const McpRequestOptions& options, McpToolResult* result);

  std::uint64_t tools_generation() const;
  std::size_t cached_tool_count() const;
  unsigned int process_id() const;
  nlohmann::json server_info() const;
  nlohmann::json capabilities() const;
  std::string negotiated_protocol_version() const;
  std::string last_transport_error() const;

  void set_tools_changed_handler(std::function<void()> handler);
  void set_log_handler(std::function<void(const nlohmann::json&)> handler);

 private:
  struct Pending {
    bool done = false;
    bool failed = false;
    nlohmann::json response;
    McpError failure;
    std::function<void(const nlohmann::json&)> on_progress;
    std::condition_variable cv;
  };

  bool connect_locked(std::string* error);
  void close_transport_locked();
  void dispatch_loop();
  void handle_message(const nlohmann::json& message);
  void respond_to_server_request(const nlohmann::json& message);
  void fail_all_pending(std::string error);
  bool initialize_locked(const McpRequestOptions& options, std::string* error);
  bool request_once(std::string_view method, const nlohmann::json& params,
                    const McpRequestOptions& options, nlohmann::json* result,
                    McpError* error);
  bool request_with_retry(std::string_view method,
                          const nlohmann::json& params,
                          const McpRequestOptions& options,
                          nlohmann::json* result, McpError* error);
  bool send_notification(std::string_view method,
                         const nlohmann::json& params);
  void send_cancellation(const std::shared_ptr<IMcpTransport>& transport,
                         std::int64_t id, std::string_view reason);

  McpClientOptions options_;
  TransportFactory transport_factory_;

  mutable std::mutex connect_mutex_;
  mutable std::mutex state_mutex_;
  std::shared_ptr<IMcpTransport> transport_;
  std::thread dispatch_thread_;
  std::atomic<bool> dispatch_stop_{false};

  std::map<std::int64_t, std::shared_ptr<Pending>> pending_;
  std::map<std::string, std::weak_ptr<Pending>> progress_tokens_;
  std::int64_t next_id_ = 1;
  bool initialized_ = false;
  bool transport_failed_ = false;
  std::string transport_error_;

  nlohmann::json server_info_ = nlohmann::json::object();
  nlohmann::json capabilities_ = nlohmann::json::object();
  std::string negotiated_protocol_version_;

  std::vector<McpToolInfo> cached_tools_;
  bool cache_valid_ = false;
  std::uint64_t tools_generation_ = 0;

  std::function<void()> tools_changed_handler_;
  std::function<void(const nlohmann::json&)> log_handler_;
};

}  // namespace kantoku::mcp
