#include "core/mcp/mcp_client.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace kantoku::mcp {
namespace {

std::string token_to_string(const nlohmann::json& token) {
  if (token.is_string()) {
    return token.get<std::string>();
  }
  return token.dump();
}

std::int64_t extract_id(const nlohmann::json& value) {
  if (value.is_number_integer()) {
    return value.get<std::int64_t>();
  }
  if (value.is_number_unsigned()) {
    return static_cast<std::int64_t>(value.get<std::uint64_t>());
  }
  return 0;
}

}  // namespace

McpClient::McpClient(McpClientOptions options,
                     TransportFactory transport_factory)
    : options_(std::move(options)),
      transport_factory_(std::move(transport_factory)) {}

McpClient::~McpClient() {
  close();
  {
    std::lock_guard<std::mutex> lock(connect_mutex_);
    close_transport_locked();
  }
}

bool McpClient::connect(std::string* error) {
  std::lock_guard<std::mutex> lock(connect_mutex_);
  return connect_locked(error);
}

bool McpClient::connect_locked(std::string* error) {
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    if (transport_ && initialized_ && !transport_failed_ &&
        transport_->alive()) {
      return true;
    }
  }

  close_transport_locked();

  if (!transport_factory_) {
    if (error != nullptr) {
      *error = "no MCP transport factory configured";
    }
    return false;
  }

  auto transport = transport_factory_();
  if (!transport) {
    if (error != nullptr) {
      *error = "failed to create MCP transport";
    }
    return false;
  }
  std::string start_error;
  if (!transport->start(&start_error)) {
    if (error != nullptr) {
      *error = start_error.empty() ? "failed to start MCP transport"
                                   : start_error;
    }
    return false;
  }

  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    transport_ = std::move(transport);
    transport_failed_ = false;
    transport_error_.clear();
    initialized_ = false;
  }
  dispatch_stop_.store(false);
  dispatch_thread_ = std::thread([this] { dispatch_loop(); });

  McpRequestOptions options;
  options.timeout_ms = options_.default_timeout_ms;
  std::string initialize_error;
  if (!initialize_locked(options, &initialize_error)) {
    close_transport_locked();
    if (error != nullptr) {
      *error = initialize_error.empty() ? "MCP initialize failed"
                                        : initialize_error;
    }
    return false;
  }
  return true;
}

void McpClient::close() {
  std::lock_guard<std::mutex> lock(connect_mutex_);
  close_transport_locked();
}

void McpClient::close_transport_locked() {
  dispatch_stop_.store(true);

  std::shared_ptr<IMcpTransport> transport;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport = transport_;
  }
  if (transport) {
    transport->close();
  }
  if (dispatch_thread_.joinable() &&
      dispatch_thread_.get_id() != std::this_thread::get_id()) {
    dispatch_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport_.reset();
    initialized_ = false;
  }
  fail_all_pending("MCP client closed");
}

bool McpClient::connected() const {
  std::lock_guard<std::mutex> connect_lock(connect_mutex_);
  std::lock_guard<std::mutex> state_lock(state_mutex_);
  return transport_ && initialized_ && !transport_failed_ &&
         transport_->alive();
}

void McpClient::dispatch_loop() {
  std::shared_ptr<IMcpTransport> transport;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport = transport_;
  }
  if (!transport) {
    return;
  }

  while (!dispatch_stop_.load()) {
    ReceiveResult received = transport->receive(100);
    switch (received.status) {
      case ReceiveStatus::Message:
        handle_message(received.message);
        break;
      case ReceiveStatus::Timeout:
        break;
      case ReceiveStatus::Closed:
        fail_all_pending(received.error.empty() ? "MCP transport closed"
                                                : received.error);
        return;
      case ReceiveStatus::Error:
        fail_all_pending(received.error.empty() ? "MCP transport error"
                                                : received.error);
        return;
    }
  }
}

void McpClient::handle_message(const nlohmann::json& message) {
  if (!message.is_object()) {
    return;
  }

  if (message.contains("id") &&
      (message.contains("result") || message.contains("error"))) {
    const std::int64_t id = extract_id(message.at("id"));
    std::shared_ptr<Pending> pending;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      const auto found = pending_.find(id);
      if (found != pending_.end()) {
        pending = found->second;
        pending->response = message;
        pending->done = true;
      }
    }
    if (pending) {
      pending->cv.notify_all();
    }
    return;
  }

  const auto method_it = message.find("method");
  if (method_it == message.end() || !method_it->is_string()) {
    return;
  }
  const std::string method = method_it->get<std::string>();

  if (message.contains("id")) {
    respond_to_server_request(message);
    return;
  }

  if (method == "notifications/tools/list_changed") {
    std::function<void()> handler;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      cache_valid_ = false;
      ++tools_generation_;
      handler = tools_changed_handler_;
    }
    if (handler) {
      handler();
    }
    return;
  }

  if (method == "notifications/progress") {
    std::function<void(const nlohmann::json&)> callback;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      const auto params = message.find("params");
      if (params != message.end() && params->is_object() &&
          params->contains("progressToken")) {
        const std::string token = token_to_string(params->at("progressToken"));
        const auto found = progress_tokens_.find(token);
        if (found != progress_tokens_.end()) {
          if (auto pending = found->second.lock()) {
            callback = [pending](const nlohmann::json& progress) {
              if (pending->on_progress) {
                pending->on_progress(progress);
              }
            };
          }
        }
      }
    }
    if (callback) {
      callback(message.value("params", nlohmann::json::object()));
    }
    return;
  }

  if (method == "notifications/message") {
    std::function<void(const nlohmann::json&)> handler;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      handler = log_handler_;
    }
    if (handler) {
      handler(message.value("params", nlohmann::json::object()));
    }
  }
}

void McpClient::respond_to_server_request(const nlohmann::json& message) {
  const std::string method = message.value("method", std::string());
  nlohmann::json response = {
      {"jsonrpc", "2.0"},
      {"id", message.at("id")},
  };
  if (method == "ping") {
    response["result"] = nlohmann::json::object();
  } else {
    response["error"] = {
        {"code", -32601},
        {"message", "method not supported by client: " + method},
    };
  }

  std::shared_ptr<IMcpTransport> transport;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport = transport_;
  }
  if (transport) {
    std::string ignored;
    transport->send(response, &ignored);
  }
}

void McpClient::fail_all_pending(std::string error) {
  std::vector<std::shared_ptr<Pending>> pending;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport_failed_ = true;
    transport_error_ = error;
    for (auto& [id, entry] : pending_) {
      (void)id;
      pending.push_back(entry);
    }
    pending_.clear();
    progress_tokens_.clear();
  }
  for (auto& entry : pending) {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      entry->failed = true;
      entry->done = true;
      entry->failure = McpError::make(
          McpErrorClass::Transport, error,
          {"check the MCP server process", "retry the request"});
    }
    entry->cv.notify_all();
  }
}

bool McpClient::initialize_locked(const McpRequestOptions& options,
                                  std::string* error) {
  nlohmann::json params = {
      {"protocolVersion", options_.protocol_version},
      {"capabilities", nlohmann::json::object()},
      {"clientInfo",
       {{"name", options_.client_name}, {"version", options_.client_version}}},
  };

  nlohmann::json result;
  McpError request_error;
  if (!request_once("initialize", params, options, &result, &request_error)) {
    if (error != nullptr) {
      *error = request_error.summary.empty() ? "MCP initialize failed"
                                             : request_error.summary;
    }
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    server_info_ = result.value("serverInfo", nlohmann::json::object());
    capabilities_ = result.value("capabilities", nlohmann::json::object());
    negotiated_protocol_version_ =
        result.value("protocolVersion", options_.protocol_version);
  }

  if (!send_notification("notifications/initialized",
                         nlohmann::json::object())) {
    if (error != nullptr) {
      *error = "failed to send notifications/initialized";
    }
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    initialized_ = true;
  }
  return true;
}

bool McpClient::send_notification(std::string_view method,
                                  const nlohmann::json& params) {
  std::shared_ptr<IMcpTransport> transport;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport = transport_;
  }
  if (!transport) {
    return false;
  }
  nlohmann::json message = {
      {"jsonrpc", "2.0"},
      {"method", std::string(method)},
      {"params", params.is_null() ? nlohmann::json::object() : params},
  };
  std::string error;
  return transport->send(message, &error);
}

void McpClient::send_cancellation(
    const std::shared_ptr<IMcpTransport>& transport, std::int64_t id,
    std::string_view reason) {
  if (!transport) {
    return;
  }
  nlohmann::json message = {
      {"jsonrpc", "2.0"},
      {"method", "notifications/cancelled"},
      {"params", {{"requestId", id}, {"reason", std::string(reason)}}},
  };
  std::string ignored;
  transport->send(message, &ignored);
}

bool McpClient::request_once(std::string_view method,
                             const nlohmann::json& params,
                             const McpRequestOptions& options,
                             nlohmann::json* result, McpError* error) {
  std::shared_ptr<IMcpTransport> transport;
  std::int64_t id = 0;
  std::shared_ptr<Pending> pending;
  std::string progress_token;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    transport = transport_;
    if (!transport || transport_failed_) {
      if (error != nullptr) {
        *error = McpError::make(
            McpErrorClass::Transport,
            transport_error_.empty() ? "MCP transport is not connected"
                                     : transport_error_,
            {"check the MCP server process", "retry the request"});
      }
      return false;
    }
    id = next_id_++;
    pending = std::make_shared<Pending>();
    pending_.emplace(id, pending);
    if (options.on_progress) {
      progress_token = "kantoku-progress-" + std::to_string(id);
      pending->on_progress = options.on_progress;
      progress_tokens_[progress_token] = pending;
    }
  }

  nlohmann::json message = {
      {"jsonrpc", "2.0"},
      {"id", id},
      {"method", std::string(method)},
  };
  nlohmann::json actual_params =
      params.is_null() ? nlohmann::json::object() : params;
  if (!progress_token.empty()) {
    if (!actual_params.contains("_meta") ||
        !actual_params.at("_meta").is_object()) {
      actual_params["_meta"] = nlohmann::json::object();
    }
    actual_params["_meta"]["progressToken"] = progress_token;
  }
  message["params"] = std::move(actual_params);

  std::string send_error;
  if (!transport->send(message, &send_error)) {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      pending_.erase(id);
      if (!progress_token.empty()) {
        progress_tokens_.erase(progress_token);
      }
    }
    if (error != nullptr) {
      *error = McpError::make(McpErrorClass::Transport,
                              send_error.empty() ? "failed to send MCP request"
                                                 : send_error,
                              {"retry the request"});
    }
    return false;
  }

  const std::int64_t timeout_ms =
      clamp_timeout_ms(options.timeout_ms > 0 ? options.timeout_ms
                                              : options_.default_timeout_ms);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

  bool timed_out = false;
  bool cancelled = false;
  while (true) {
    if (options.is_cancelled && options.is_cancelled()) {
      cancelled = true;
      break;
    }
    std::unique_lock<std::mutex> lock(state_mutex_);
    if (pending->done) {
      break;
    }
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero()) {
      timed_out = true;
      break;
    }
    const auto wait = std::min(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::milliseconds(50)),
        remaining);
    pending->cv.wait_for(lock, wait);
  }

  bool done = false;
  bool failed = false;
  nlohmann::json response;
  McpError failure;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    done = pending->done;
    failed = pending->failed;
    response = pending->response;
    failure = pending->failure;
    pending_.erase(id);
    if (!progress_token.empty()) {
      progress_tokens_.erase(progress_token);
    }
  }

  if (!done && (timed_out || cancelled)) {
    send_cancellation(transport, id, timed_out ? "timeout" : "cancelled");
    if (error != nullptr) {
      *error = McpError::make(
          timed_out ? McpErrorClass::Timeout : McpErrorClass::Cancelled,
          timed_out ? "MCP request timed out after " +
                          std::to_string(timeout_ms) + " ms"
                    : "MCP request was cancelled",
          {"increase the timeout", "check the MCP server responsiveness"});
    }
    return false;
  }

  if (failed) {
    if (error != nullptr) {
      *error = failure.ok()
                   ? McpError::make(McpErrorClass::Transport,
                                    "MCP transport failed")
                   : failure;
    }
    return false;
  }

  if (response.contains("error")) {
    if (error != nullptr) {
      *error = normalize_rpc_error(response.at("error"));
    }
    return false;
  }

  if (result != nullptr) {
    *result = response.value("result", nlohmann::json::object());
  }
  return true;
}

bool McpClient::request_with_retry(std::string_view method,
                                   const nlohmann::json& params,
                                   const McpRequestOptions& options,
                                   nlohmann::json* result, McpError* error) {
  const int attempts = std::max(0, options_.max_retries) + 1;
  McpError last_error;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    std::string connect_error;
    if (!connect(&connect_error)) {
      last_error = McpError::make(
          McpErrorClass::Transport,
          connect_error.empty() ? "failed to connect to MCP server"
                                : connect_error,
          {"check the MCP server command and mcp.json"});
    } else if (request_once(method, params, options, result, &last_error)) {
      return true;
    }

    if (last_error.error_class != McpErrorClass::Transport) {
      break;
    }
    {
      std::lock_guard<std::mutex> lock(connect_mutex_);
      close_transport_locked();
    }
    if (attempt + 1 < attempts && options_.reconnect_backoff_ms > 0) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(options_.reconnect_backoff_ms));
    }
  }
  if (error != nullptr) {
    *error = last_error;
  }
  return false;
}

bool McpClient::list_tools(std::vector<McpToolInfo>* tools, bool refresh,
                           const McpRequestOptions& options, McpError* error) {
  std::uint64_t generation_at_start = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!refresh && cache_valid_) {
      if (tools != nullptr) {
        *tools = cached_tools_;
      }
      return true;
    }
    generation_at_start = tools_generation_;
  }

  std::vector<McpToolInfo> collected;
  nlohmann::json cursor;
  for (int page = 0; page < 100; ++page) {
    nlohmann::json params = nlohmann::json::object();
    if (!cursor.is_null() && cursor.is_string() &&
        !cursor.get<std::string>().empty()) {
      params["cursor"] = cursor;
    }
    nlohmann::json result;
    McpError request_error;
    if (!request_with_retry("tools/list", params, options, &result,
                            &request_error)) {
      if (error != nullptr) {
        *error = request_error;
      }
      return false;
    }
    if (result.contains("tools") && result.at("tools").is_array()) {
      for (const auto& entry : result.at("tools")) {
        if (!entry.is_object()) {
          continue;
        }
        McpToolInfo info;
        info.server = options_.server_name;
        info.name = entry.value("name", std::string());
        if (info.name.empty()) {
          continue;
        }
        info.description = entry.value("description", std::string());
        info.input_schema =
            entry.value("inputSchema", nlohmann::json::object());
        info.annotations =
            entry.value("annotations", nlohmann::json::object());
        if (info.annotations.is_object()) {
          info.read_only = info.annotations.value("readOnlyHint", false);
          info.destructive = info.annotations.value("destructiveHint", false);
          info.idempotent = info.annotations.value("idempotentHint", false);
          info.open_world = info.annotations.value("openWorldHint", false);
        }
        collected.push_back(std::move(info));
      }
    }
    cursor = result.value("nextCursor", nlohmann::json());
    if (cursor.is_null() || (cursor.is_string() && cursor.get<std::string>().empty())) {
      break;
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (tools_generation_ == generation_at_start) {
      cached_tools_ = collected;
      cache_valid_ = true;
    }
  }
  if (tools != nullptr) {
    *tools = std::move(collected);
  }
  return true;
}

bool McpClient::call_tool(std::string_view name,
                          const nlohmann::json& arguments,
                          const McpRequestOptions& options,
                          McpToolResult* result) {
  if (result == nullptr) {
    return false;
  }
  *result = McpToolResult{};

  nlohmann::json params = {
      {"name", std::string(name)},
      {"arguments", arguments.is_null() ? nlohmann::json::object() : arguments},
  };
  nlohmann::json response;
  McpError error;
  if (!request_with_retry("tools/call", params, options, &response, &error)) {
    result->ok = false;
    result->error = error;
    result->text = error.render();
    return false;
  }

  extract_tool_content(response, result);
  if (result->is_error) {
    result->ok = false;
    result->error = McpError::make(
        McpErrorClass::Tool,
        result->text.empty() ? "MCP tool returned an error" : result->text,
        {"inspect the tool arguments", "retry with corrected input"});
  }
  return result->ok;
}

std::uint64_t McpClient::tools_generation() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return tools_generation_;
}

std::size_t McpClient::cached_tool_count() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return cached_tools_.size();
}

unsigned int McpClient::process_id() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return transport_ ? transport_->process_id() : 0;
}

nlohmann::json McpClient::server_info() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return server_info_;
}

nlohmann::json McpClient::capabilities() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return capabilities_;
}

std::string McpClient::negotiated_protocol_version() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return negotiated_protocol_version_;
}

std::string McpClient::last_transport_error() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return transport_error_;
}

void McpClient::set_tools_changed_handler(std::function<void()> handler) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  tools_changed_handler_ = std::move(handler);
}

void McpClient::set_log_handler(
    std::function<void(const nlohmann::json&)> handler) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  log_handler_ = std::move(handler);
}

}  // namespace kantoku::mcp
