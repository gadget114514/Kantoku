#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace kantoku::mcp {

enum class ReceiveStatus { Message, Timeout, Closed, Error };

struct ReceiveResult {
  ReceiveStatus status = ReceiveStatus::Timeout;
  nlohmann::json message;
  std::string error;
};

// Thread-safe queue used by the byte-stream transports to hand parsed
// messages to the MCP client.
class MessageQueue {
 public:
  void push(nlohmann::json message);
  void push_error(std::string error);
  void close();

  ReceiveResult pop(int timeout_ms);

 private:
  std::mutex mutex_;
  std::condition_variable condition_;
  std::deque<ReceiveResult> items_;
  bool closed_ = false;
};

// Reassembles newline-delimited JSON messages from arbitrary pipe chunks.
class LineAssembler {
 public:
  void append(std::string_view data);
  bool next(std::string* line);
  void reset();

 private:
  std::string buffer_;
};

std::string encode_mcp_message(const nlohmann::json& message);
bool parse_mcp_message(std::string_view line, nlohmann::json* message,
                       std::string* error);

// A bidirectional MCP message transport.
class IMcpTransport {
 public:
  virtual ~IMcpTransport() = default;

  virtual bool start(std::string* error) = 0;
  virtual bool send(const nlohmann::json& message, std::string* error) = 0;
  virtual ReceiveResult receive(int timeout_ms) = 0;
  virtual void close() = 0;
  virtual bool alive() const = 0;
  virtual unsigned int process_id() const { return 0; }
  virtual std::string stderr_output() const { return {}; }
};

}  // namespace kantoku::mcp
