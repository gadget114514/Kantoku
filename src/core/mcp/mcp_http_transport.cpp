#include "core/mcp/mcp_http_transport.h"

#include <algorithm>
#include <cctype>
#include <utility>

#include "core/exec/text.h"
#include "platform/platform.h"

namespace kantoku::mcp {
namespace {

std::string lowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

std::string find_header(std::string_view headers, std::string_view name) {
  const std::string wanted = lowercase(std::string(name));
  std::size_t pos = 0;
  while (pos < headers.size()) {
    const std::size_t end = headers.find("\r\n", pos);
    const std::string_view line =
        headers.substr(pos, end == std::string_view::npos
                                ? headers.size() - pos
                                : end - pos);
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos &&
        lowercase(std::string(line.substr(0, colon))) == wanted) {
      std::string_view value = line.substr(colon + 1);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
      }
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
      }
      return std::string(value);
    }
    if (end == std::string_view::npos) {
      break;
    }
    pos = end + 2;
  }
  return {};
}

void push_json_or_array(MessageQueue* queue, const nlohmann::json& value) {
  if (value.is_array()) {
    for (const auto& item : value) {
      if (item.is_object()) {
        queue->push(item);
      }
    }
    return;
  }
  if (value.is_object()) {
    queue->push(value);
  }
}

}  // namespace

HttpMcpTransport::HttpMcpTransport(HttpMcpTransportOptions options,
                                   std::unique_ptr<platform::IHttpClient> http)
    : options_(std::move(options)), http_(std::move(http)) {}

HttpMcpTransport::~HttpMcpTransport() {
  close();
  if (worker_.joinable()) {
    worker_.join();
  }
}

bool HttpMcpTransport::start(std::string* error) {
  if (worker_.joinable()) {
    return true;
  }
  if (!http_) {
    if (error != nullptr) {
      *error = "no HTTP client available";
    }
    return false;
  }
  if (options_.url.empty()) {
    if (error != nullptr) {
      *error = "HTTP MCP server has no url";
    }
    return false;
  }
  stopping_ = false;
  worker_ = std::thread([this] { worker_loop(); });
  return true;
}

bool HttpMcpTransport::send(const nlohmann::json& message,
                            std::string* error) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      if (error != nullptr) {
        *error = "HTTP transport is closed";
      }
      return false;
    }
    outgoing_.push_back(message);
  }
  condition_.notify_one();
  return true;
}

ReceiveResult HttpMcpTransport::receive(int timeout_ms) {
  return incoming_.pop(timeout_ms);
}

void HttpMcpTransport::close() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      return;
    }
    stopping_ = true;
  }
  condition_.notify_all();
  incoming_.close();
}

bool HttpMcpTransport::alive() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return !stopping_;
}

std::string HttpMcpTransport::session_id() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return session_id_;
}

void HttpMcpTransport::worker_loop() {
  while (true) {
    nlohmann::json message;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      condition_.wait(lock, [this] { return stopping_ || !outgoing_.empty(); });
      if (outgoing_.empty()) {
        if (stopping_) {
          return;
        }
        continue;
      }
      message = std::move(outgoing_.front());
      outgoing_.pop_front();
    }
    perform_request(message);
  }
}

void HttpMcpTransport::perform_request(const nlohmann::json& message) {
  platform::HttpRequest request;
  request.method = "POST";
  request.url = options_.url;
  request.timeout_ms = options_.request_timeout_ms;
  request.headers.emplace_back("Content-Type", "application/json");
  request.headers.emplace_back("Accept", "application/json, text/event-stream");
  for (const auto& header : options_.headers) {
    request.headers.push_back(header);
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_id_.empty()) {
      request.headers.emplace_back("Mcp-Session-Id", session_id_);
    }
  }
  request.body = message.dump();

  platform::HttpResponse response = http_->send(request);
  if (!response.error.empty()) {
    incoming_.push_error("HTTP MCP transport error: " + response.error);
    return;
  }
  if (response.canceled) {
    incoming_.push_error("HTTP MCP transport request cancelled");
    return;
  }

  update_session_id(response.headers);

  if (response.status_code == 202 || response.body.empty()) {
    return;
  }

  if (response.status_code < 200 || response.status_code >= 300) {
    nlohmann::json parsed;
    try {
      parsed = nlohmann::json::parse(response.body);
    } catch (const nlohmann::json::exception&) {
      incoming_.push_error(
          "HTTP MCP server returned status " +
          std::to_string(response.status_code) + ": " +
          exec::truncate_utf8_head(response.body, 512));
      return;
    }
    if (parsed.is_object() && parsed.contains("error")) {
      parsed["jsonrpc"] = parsed.value("jsonrpc", std::string("2.0"));
      if (!parsed.contains("id") && message.contains("id")) {
        parsed["id"] = message.at("id");
      }
      incoming_.push(parsed);
    } else {
      incoming_.push_error("HTTP MCP server returned status " +
                           std::to_string(response.status_code));
    }
    return;
  }

  handle_body(response.body, find_header(response.headers, "Content-Type"));
}

void HttpMcpTransport::handle_body(std::string_view body,
                                   std::string_view content_type) {
  const std::string type = lowercase(std::string(content_type));
  if (type.find("text/event-stream") != std::string::npos) {
    std::string data;
    std::size_t pos = 0;
    const auto dispatch = [&] {
      if (data.empty()) {
        return;
      }
      std::string payload = std::move(data);
      data.clear();
      if (payload == "[DONE]") {
        return;
      }
      try {
        push_json_or_array(&incoming_, nlohmann::json::parse(payload));
      } catch (const nlohmann::json::exception&) {
        incoming_.push_error("invalid SSE JSON from MCP server");
      }
    };
    while (pos <= body.size()) {
      const std::size_t end = body.find('\n', pos);
      std::string_view line =
          body.substr(pos, end == std::string_view::npos ? body.size() - pos
                                                         : end - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      if (line.empty()) {
        dispatch();
      } else if (line.rfind("data:", 0) == 0) {
        std::string_view value = line.substr(5);
        if (!value.empty() && value.front() == ' ') {
          value.remove_prefix(1);
        }
        if (!data.empty()) {
          data.push_back('\n');
        }
        data.append(value);
      }
      if (end == std::string_view::npos) {
        break;
      }
      pos = end + 1;
    }
    dispatch();
    return;
  }

  try {
    push_json_or_array(&incoming_, nlohmann::json::parse(body));
  } catch (const nlohmann::json::exception&) {
    incoming_.push_error("invalid JSON from MCP HTTP server");
  }
}

void HttpMcpTransport::update_session_id(std::string_view headers) {
  const std::string session = find_header(headers, "Mcp-Session-Id");
  if (session.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  session_id_ = session;
}

}  // namespace kantoku::mcp
