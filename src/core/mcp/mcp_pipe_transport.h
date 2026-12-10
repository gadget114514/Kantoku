#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/mcp/mcp_transport.h"

namespace kantoku::platform {
class IByteStream;
}

namespace kantoku::mcp {

// MCP over a Windows Named Pipe (byte stream, newline-delimited JSON-RPC).
class NamedPipeMcpTransport final : public IMcpTransport {
 public:
  NamedPipeMcpTransport(std::string pipe_name, int connect_timeout_ms = 5000);
  ~NamedPipeMcpTransport() override;

  bool start(std::string* error) override;
  bool send(const nlohmann::json& message, std::string* error) override;
  ReceiveResult receive(int timeout_ms) override;
  void close() override;
  bool alive() const override;

 private:
  void read_loop();

  std::string pipe_name_;
  int connect_timeout_ms_ = 5000;
  std::unique_ptr<platform::IByteStream> stream_;
  MessageQueue queue_;
  std::thread read_thread_;
  std::atomic<bool> stopping_{false};
  std::mutex write_mutex_;
};

}  // namespace kantoku::mcp
