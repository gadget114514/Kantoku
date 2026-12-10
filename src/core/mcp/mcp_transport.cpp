#include "core/mcp/mcp_transport.h"

#include <chrono>
#include <utility>

namespace kantoku::mcp {

void MessageQueue::push(nlohmann::json message) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    items_.push_back(ReceiveResult{ReceiveStatus::Message, std::move(message), {}});
  }
  condition_.notify_all();
}

void MessageQueue::push_error(std::string error) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    items_.push_back(ReceiveResult{ReceiveStatus::Error, {}, std::move(error)});
  }
  condition_.notify_all();
}

void MessageQueue::close() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
  }
  condition_.notify_all();
}

ReceiveResult MessageQueue::pop(int timeout_ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  const auto ready = [this] { return closed_ || !items_.empty(); };
  if (!ready()) {
    if (timeout_ms <= 0) {
      condition_.wait(lock, ready);
    } else if (condition_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                  ready) == false) {
      return ReceiveResult{ReceiveStatus::Timeout, {}, {}};
    }
  }
  if (!items_.empty()) {
    ReceiveResult result = std::move(items_.front());
    items_.pop_front();
    return result;
  }
  return ReceiveResult{ReceiveStatus::Closed, {},
                       "MCP transport closed"};
}

void LineAssembler::append(std::string_view data) { buffer_.append(data); }

bool LineAssembler::next(std::string* line) {
  const std::size_t newline = buffer_.find('\n');
  if (newline == std::string::npos) {
    return false;
  }
  std::string extracted = buffer_.substr(0, newline);
  buffer_.erase(0, newline + 1);
  if (!extracted.empty() && extracted.back() == '\r') {
    extracted.pop_back();
  }
  if (line != nullptr) {
    *line = std::move(extracted);
  }
  return true;
}

void LineAssembler::reset() { buffer_.clear(); }

std::string encode_mcp_message(const nlohmann::json& message) {
  std::string encoded = message.dump();
  encoded.push_back('\n');
  return encoded;
}

bool parse_mcp_message(std::string_view line, nlohmann::json* message,
                       std::string* error) {
  if (line.empty()) {
    return false;
  }
  try {
    nlohmann::json parsed = nlohmann::json::parse(line);
    if (!parsed.is_object()) {
      if (error != nullptr) {
        *error = "MCP message is not a JSON object";
      }
      return false;
    }
    if (message != nullptr) {
      *message = std::move(parsed);
    }
    return true;
  } catch (const nlohmann::json::exception& exception) {
    if (error != nullptr) {
      *error = std::string("invalid MCP JSON: ") + exception.what();
    }
    return false;
  }
}

}  // namespace kantoku::mcp
