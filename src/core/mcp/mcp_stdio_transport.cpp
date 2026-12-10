#include "core/mcp/mcp_stdio_transport.h"

#include <utility>

#include "platform/platform.h"

namespace kantoku::mcp {

StdioMcpTransport::StdioMcpTransport(McpServerConfig config)
    : config_(std::move(config)) {}

StdioMcpTransport::~StdioMcpTransport() {
  close();
  if (stdout_thread_.joinable()) {
    stdout_thread_.join();
  }
  if (stderr_thread_.joinable()) {
    stderr_thread_.join();
  }
  process_.reset();
}

bool StdioMcpTransport::start(std::string* error) {
  if (process_) {
    return true;
  }
  process_ = platform::make_child_process();
  if (!process_) {
    if (error != nullptr) {
      *error = "failed to create child process";
    }
    return false;
  }

  platform::ChildProcessRequest request;
  request.argv.push_back(config_.command);
  request.argv.insert(request.argv.end(), config_.args.begin(),
                      config_.args.end());
  request.env_extra = config_.env;
  request.working_directory = config_.working_directory;

  if (!process_->start(request, error)) {
    process_.reset();
    return false;
  }

  stopping_.store(false);
  stdout_thread_ = std::thread([this] { stdout_loop(); });
  stderr_thread_ = std::thread([this] { stderr_loop(); });
  return true;
}

bool StdioMcpTransport::send(const nlohmann::json& message,
                             std::string* error) {
  std::lock_guard<std::mutex> lock(write_mutex_);
  if (!process_) {
    if (error != nullptr) {
      *error = "stdio transport is not started";
    }
    return false;
  }
  return process_->write_stdin(encode_mcp_message(message), error);
}

ReceiveResult StdioMcpTransport::receive(int timeout_ms) {
  return queue_.pop(timeout_ms);
}

void StdioMcpTransport::close() {
  if (stopping_.exchange(true)) {
    return;
  }
  if (process_) {
    process_->close_stdin();
    process_->terminate();
  }
  queue_.close();
  if (stdout_thread_.joinable() &&
      stdout_thread_.get_id() != std::this_thread::get_id()) {
    stdout_thread_.join();
  }
  if (stderr_thread_.joinable() &&
      stderr_thread_.get_id() != std::this_thread::get_id()) {
    stderr_thread_.join();
  }
}

bool StdioMcpTransport::alive() const {
  return process_ && !stopping_.load() && process_->running();
}

unsigned int StdioMcpTransport::process_id() const {
  return process_ ? process_->pid() : 0;
}

std::string StdioMcpTransport::stderr_output() const {
  std::lock_guard<std::mutex> lock(stderr_mutex_);
  return stderr_;
}

void StdioMcpTransport::stdout_loop() {
  LineAssembler assembler;
  char buffer[8192];
  while (!stopping_.load()) {
    std::string error;
    const int read = process_->read_stdout(buffer, sizeof(buffer), &error);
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
    queue_.push_error(error.empty() ? "stdio read failed" : error);
    queue_.close();
    return;
  }
  queue_.close();
}

void StdioMcpTransport::stderr_loop() {
  char buffer[4096];
  while (!stopping_.load()) {
    std::string error;
    const int read = process_->read_stderr(buffer, sizeof(buffer), &error);
    if (read > 0) {
      std::lock_guard<std::mutex> lock(stderr_mutex_);
      if (stderr_.size() < 65536) {
        stderr_.append(buffer, static_cast<std::size_t>(read));
      }
      continue;
    }
    return;
  }
}

}  // namespace kantoku::mcp
