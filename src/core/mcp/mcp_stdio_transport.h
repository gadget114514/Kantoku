#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_transport.h"

namespace kantoku::platform {
class IChildProcess;
}

namespace kantoku::mcp {

// MCP stdio transport. The child process stays alive for the lifetime of the
// transport (and therefore across MCP sessions handled by one manager).
class StdioMcpTransport final : public IMcpTransport {
 public:
  explicit StdioMcpTransport(McpServerConfig config);
  ~StdioMcpTransport() override;

  bool start(std::string* error) override;
  bool send(const nlohmann::json& message, std::string* error) override;
  ReceiveResult receive(int timeout_ms) override;
  void close() override;
  bool alive() const override;
  unsigned int process_id() const override;
  std::string stderr_output() const override;

 private:
  void stdout_loop();
  void stderr_loop();

  McpServerConfig config_;
  std::unique_ptr<platform::IChildProcess> process_;
  MessageQueue queue_;
  std::thread stdout_thread_;
  std::thread stderr_thread_;
  std::atomic<bool> stopping_{false};
  std::mutex write_mutex_;
  mutable std::mutex stderr_mutex_;
  std::string stderr_;
};

}  // namespace kantoku::mcp
