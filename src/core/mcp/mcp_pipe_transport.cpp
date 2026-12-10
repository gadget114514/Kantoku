#include "core/mcp/mcp_pipe_transport.h"

#include <utility>

#include "platform/platform.h"

namespace kantoku::mcp {

NamedPipeMcpTransport::NamedPipeMcpTransport(std::string pipe_name,
                                             int connect_timeout_ms)
    : pipe_name_(std::move(pipe_name)),
      connect_timeout_ms_(connect_timeout_ms) {}

NamedPipeMcpTransport::~NamedPipeMcpTransport() {
  close();
  if (read_thread_.joinable()) {
    read_thread_.join();
  }
  stream_.reset();
}

bool NamedPipeMcpTransport::start(std::string* error) {
  if (stream_) {
    return true;
  }
  stream_ = platform::connect_named_pipe(pipe_name_, connect_timeout_ms_, error);
  if (!stream_) {
    return false;
  }
  stopping_.store(false);
  read_thread_ = std::thread([this] { read_loop(); });
  return true;
}

bool NamedPipeMcpTransport::send(const nlohmann::json& message,
                                 std::string* error) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  if (!stream_) {
    if (error != nullptr) {
      *error = "named pipe transport is not started";
    }
    return false;
  }
  return stream_->write(encode_mcp_message(message), error);
}

ReceiveResult NamedPipeMcpTransport::receive(int timeout_ms) {
  return queue_.pop(timeout_ms);
}

void NamedPipeMcpTransport::close() {
  if (stopping_.exchange(true)) {
    return;
  }
  if (stream_) {
    stream_->close();
  }
  queue_.close();
  if (read_thread_.joinable() &&
      read_thread_.get_id() != std::this_thread::get_id()) {
    read_thread_.join();
  }
}

bool NamedPipeMcpTransport::alive() const {
  return stream_ && !stopping_.load() && stream_->connected();
}

void NamedPipeMcpTransport::read_loop() {
  LineAssembler assembler;
  char buffer[8192];
  while (!stopping_.load()) {
    std::string error;
    const int read = stream_->read(buffer, sizeof(buffer), &error);
    if (read > 0) {
      assembler.append(std::string_view(buffer, static_cast<std::size_t>(read)));
      std::string line;
      while (assembler.next(&line)) {
        if (line.empty()) {
          continue;
        }
        nlohmann::json message;
        std::string parse_error;
        if (parse_mcp_message(line, &message, &parse_error)) {
          queue_.push(std::move(message));
        }
      }
      continue;
    }
    if (read == 0) {
      queue_.close();
      return;
    }
    queue_.push_error(error.empty() ? "named pipe read failed" : error);
    queue_.close();
    return;
  }
  queue_.close();
}

}  // namespace kantoku::mcp
