#include "core/proxy/llm_proxy.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <sstream>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace kantoku::proxy {
namespace {

constexpr std::size_t kMaxConcurrentClients = 64;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
void close_native_socket(NativeSocket s) {
  if (s != kInvalidSocket) {
    ::closesocket(s);
  }
}
void shutdown_native_socket(NativeSocket s) {
  if (s != kInvalidSocket) {
    ::shutdown(s, SD_BOTH);
  }
}
bool ensure_winsock_initialized() {
  static const bool ok = []() {
    WSADATA wsa{};
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }();
  return ok;
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
void close_native_socket(NativeSocket s) {
  if (s >= 0) {
    ::close(s);
  }
}
void shutdown_native_socket(NativeSocket s) {
  if (s >= 0) {
    ::shutdown(s, SHUT_RDWR);
  }
}
bool ensure_winsock_initialized() { return true; }
#endif

struct SocketGuard {
  NativeSocket sock = kInvalidSocket;
  ~SocketGuard() { close_native_socket(sock); }
  SocketGuard(const SocketGuard&) = delete;
  SocketGuard& operator=(const SocketGuard&) = delete;
  explicit SocketGuard(NativeSocket s) : sock(s) {}
};

bool send_all(NativeSocket sock, std::string_view data) {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const int chunk = static_cast<int>(
        std::min<std::size_t>(data.size() - sent, 65536));
    const int n = ::send(sock, data.data() + sent, chunk, 0);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

std::string lowercase_ascii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string trim_ascii(std::string_view text) {
  std::size_t start = 0;
  while (start < text.size() &&
         (text[start] == ' ' || text[start] == '\t' || text[start] == '\r' ||
          text[start] == '\n')) {
    ++start;
  }
  std::size_t end = text.size();
  while (end > start &&
         (text[end - 1] == ' ' || text[end - 1] == '\t' ||
          text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(start, end - start));
}

struct HttpRequestParsed {
  std::string method;
  std::string path;
  std::string body;
};

constexpr std::size_t kMaxHttpBodyBytes = 16 * 1024 * 1024;

bool read_http_request(NativeSocket sock, HttpRequestParsed* out,
                       std::string* out_error) {
  std::string buffer;
  char chunk[4096];
  std::size_t header_end = std::string::npos;
  while ((header_end = buffer.find("\r\n\r\n")) == std::string::npos) {
    if (buffer.size() > 65536) {
      if (out_error) *out_error = "HTTP headers too large";
      return false;
    }
    const int n = ::recv(sock, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      if (out_error) *out_error = "connection closed before headers";
      return false;
    }
    buffer.append(chunk, static_cast<std::size_t>(n));
  }

  const std::string header_block = buffer.substr(0, header_end);
  std::istringstream header_stream(header_block);
  std::string request_line;
  if (!std::getline(header_stream, request_line)) {
    if (out_error) *out_error = "empty HTTP request line";
    return false;
  }
  if (!request_line.empty() && request_line.back() == '\r') {
    request_line.pop_back();
  }
  {
    std::istringstream line_stream(request_line);
    std::string target;
    line_stream >> out->method >> target;
    if (out->method.empty() || target.empty()) {
      if (out_error) *out_error = "malformed HTTP request line";
      return false;
    }
    const std::size_t qpos = target.find('?');
    out->path = qpos == std::string::npos ? target : target.substr(0, qpos);
  }

  std::size_t content_length = 0;
  std::string line;
  while (std::getline(header_stream, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string key = lowercase_ascii(trim_ascii(line.substr(0, colon)));
    const std::string val = trim_ascii(line.substr(colon + 1));
    if (key == "content-length") {
      try {
        content_length = static_cast<std::size_t>(std::stoull(val));
      } catch (...) {
        if (out_error) *out_error = "invalid Content-Length";
        return false;
      }
    }
  }
  if (content_length > kMaxHttpBodyBytes) {
    if (out_error) *out_error = "request body too large";
    return false;
  }

  const std::size_t body_offset = header_end + 4;
  out->body = buffer.substr(body_offset);
  while (out->body.size() < content_length) {
    const int n = ::recv(sock, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      if (out_error) *out_error = "unexpected EOF while reading body";
      return false;
    }
    out->body.append(chunk, static_cast<std::size_t>(n));
  }
  if (out->body.size() > content_length) {
    out->body.resize(content_length);
  }
  return true;
}

void send_json_response(NativeSocket sock, int status_code,
                        std::string_view status_text,
                        const nlohmann::json& payload) {
  const std::string body = payload.dump();
  std::ostringstream headers;
  headers << "HTTP/1.1 " << status_code << " " << status_text << "\r\n"
          << "Content-Type: application/json\r\n"
          << "Content-Length: " << body.size() << "\r\n"
          << "Connection: close\r\n\r\n";
  send_all(sock, headers.str());
  send_all(sock, body);
}

void send_sse_headers(NativeSocket sock) {
  const std::string headers =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream\r\n"
      "Cache-Control: no-cache\r\n"
      "Connection: close\r\n\r\n";
  send_all(sock, headers);
}

std::string next_response_id(std::string_view prefix) {
  static std::atomic<std::uint64_t> seq{0};
  return std::string(prefix) + std::to_string(++seq);
}

std::string flatten_content_field(const nlohmann::json& content) {
  if (content.is_string()) {
    return content.get<std::string>();
  }
  if (!content.is_array()) {
    return {};
  }
  std::string out;
  for (const auto& item : content) {
    if (item.is_object() && item.value("type", std::string()) == "text" &&
        item.contains("text") && item.at("text").is_string()) {
      out += item.at("text").get<std::string>();
    }
  }
  return out;
}

llm::StreamResult default_execute(const ProxyTarget& target,
                                  const llm::LlmRequest& request,
                                  const llm::EventCallback& on_event,
                                  const llm::AbortPredicate& is_cancelled) {
  auto http = platform::make_http_client();
  if (!http) {
    llm::StreamResult result;
    result.status = llm::StreamStatus::Failed;
    result.error = "HTTP client unavailable";
    result.error_class = "transport_error";
    return result;
  }
  auto provider = llm::make_provider(target.provider, *http);
  if (!provider) {
    llm::StreamResult result;
    result.status = llm::StreamStatus::Failed;
    result.error = "failed to create provider";
    result.error_class = "config_error";
    return result;
  }
  return provider->stream(request, on_event, is_cancelled);
}

}  // namespace

std::string proxy_api_mode_to_string(ProxyApiMode mode) {
  switch (mode) {
    case ProxyApiMode::OpenAi:
      return "openai";
    case ProxyApiMode::Anthropic:
      return "anthropic";
    case ProxyApiMode::Both:
    default:
      return "both";
  }
}

ProxyApiMode parse_proxy_api_mode(std::string_view text) {
  const std::string lower = lowercase_ascii(trim_ascii(text));
  if (lower == "openai") return ProxyApiMode::OpenAi;
  if (lower == "anthropic") return ProxyApiMode::Anthropic;
  return ProxyApiMode::Both;
}

nlohmann::json ProxyConfig::to_json() const {
  return {
      {"enabled", enabled},
      {"port", port},
      {"apiMode", proxy_api_mode_to_string(api_mode)},
      {"primaryProvider", primary_provider},
      {"primaryModel", primary_model},
      {"fallbackFree", fallback_free},
  };
}

ProxyConfig ProxyConfig::from_json(const nlohmann::json& value) {
  ProxyConfig cfg;
  if (!value.is_object()) return cfg;
  if (value.contains("enabled") && value.at("enabled").is_boolean()) {
    cfg.enabled = value.at("enabled").get<bool>();
  }
  if (value.contains("port") && value.at("port").is_number_integer()) {
    const int p = value.at("port").get<int>();
    if (p >= 1024 && p <= 65535) {
      cfg.port = p;
    }
  }
  if (value.contains("apiMode") && value.at("apiMode").is_string()) {
    cfg.api_mode = parse_proxy_api_mode(value.at("apiMode").get<std::string>());
  }
  if (value.contains("primaryProvider") &&
      value.at("primaryProvider").is_string()) {
    cfg.primary_provider = value.at("primaryProvider").get<std::string>();
  }
  if (value.contains("primaryModel") && value.at("primaryModel").is_string()) {
    cfg.primary_model = value.at("primaryModel").get<std::string>();
  }
  if (value.contains("fallbackFree") && value.at("fallbackFree").is_boolean()) {
    cfg.fallback_free = value.at("fallbackFree").get<bool>();
  }
  return cfg;
}

nlohmann::json ProxyStats::to_json() const {
  return {
      {"requestsTotal", requests_total},
      {"requestsSucceeded", requests_succeeded},
      {"requestsFailed", requests_failed},
      {"fallbacksTriggered", fallbacks_triggered},
      {"lastProvider", last_provider},
      {"lastModel", last_model},
      {"lastError", last_error},
  };
}

bool parse_openai_chat_request(const nlohmann::json& body,
                               llm::LlmRequest* out_request,
                               bool* out_stream,
                               std::string* out_error) {
  if (!body.is_object()) {
    if (out_error) *out_error = "request body must be a JSON object";
    return false;
  }
  if (!body.contains("messages") || !body.at("messages").is_array()) {
    if (out_error) *out_error = "messages array is required";
    return false;
  }

  llm::LlmRequest req;
  req.model = body.value("model", std::string());
  if (body.contains("temperature") && body.at("temperature").is_number()) {
    req.temperature = body.at("temperature").get<double>();
  }
  if (body.contains("max_tokens") && body.at("max_tokens").is_number_integer()) {
    req.max_tokens = body.at("max_tokens").get<int>();
  } else if (body.contains("max_completion_tokens") &&
             body.at("max_completion_tokens").is_number_integer()) {
    req.max_tokens = body.at("max_completion_tokens").get<int>();
  }
  *out_stream = body.value("stream", false);

  for (const auto& msg : body.at("messages")) {
    if (!msg.is_object()) continue;
    const std::string role = msg.value("role", std::string("user"));
    const std::string text =
        msg.contains("content") ? flatten_content_field(msg.at("content"))
                                : std::string();
    if (role == "system" || role == "developer") {
      if (!text.empty()) {
        if (!req.system.empty()) req.system += "\n\n";
        req.system += text;
      }
      continue;
    }

    llm::LlmMessage m;
    m.role = role;
    m.content = text;
    if (msg.contains("name") && msg.at("name").is_string()) {
      m.name = msg.at("name").get<std::string>();
    }
    if (msg.contains("tool_call_id") && msg.at("tool_call_id").is_string()) {
      m.tool_call_id = msg.at("tool_call_id").get<std::string>();
    }
    if (role == "assistant" && msg.contains("tool_calls") &&
        msg.at("tool_calls").is_array()) {
      if (!text.empty()) {
        llm::ContentBlock tb;
        tb.type = llm::ContentBlockType::Text;
        tb.text = text;
        m.blocks.push_back(std::move(tb));
      }
      for (const auto& tc : msg.at("tool_calls")) {
        if (!tc.is_object()) continue;
        const auto fn = tc.value("function", nlohmann::json::object());
        llm::ContentBlock cb;
        cb.type = llm::ContentBlockType::ToolUse;
        cb.id = tc.value("id", std::string());
        cb.name = fn.value("name", std::string());
        const std::string args = fn.value("arguments", std::string("{}"));
        auto parsed = nlohmann::json::parse(args, nullptr, false);
        cb.input = parsed.is_object() ? std::move(parsed)
                                      : nlohmann::json::object();
        m.blocks.push_back(std::move(cb));
      }
    }
    req.messages.push_back(std::move(m));
  }

  if (body.contains("tools") && body.at("tools").is_array()) {
    for (const auto& tool : body.at("tools")) {
      if (!tool.is_object()) continue;
      const auto fn = tool.value("type", std::string()) == "function" &&
                              tool.contains("function") &&
                              tool.at("function").is_object()
                          ? tool.at("function")
                          : tool;
      llm::LlmTool t;
      t.name = fn.value("name", std::string());
      if (t.name.empty()) continue;
      t.description = fn.value("description", std::string());
      if (fn.contains("parameters") && fn.at("parameters").is_object()) {
        t.parameters = fn.at("parameters");
      }
      req.tools.push_back(std::move(t));
    }
  }

  *out_request = std::move(req);
  return true;
}

bool parse_anthropic_messages_request(const nlohmann::json& body,
                                      llm::LlmRequest* out_request,
                                      bool* out_stream,
                                      std::string* out_error) {
  if (!body.is_object()) {
    if (out_error) *out_error = "request body must be a JSON object";
    return false;
  }
  if (!body.contains("messages") || !body.at("messages").is_array()) {
    if (out_error) *out_error = "messages array is required";
    return false;
  }

  llm::LlmRequest req;
  req.model = body.value("model", std::string());
  if (body.contains("temperature") && body.at("temperature").is_number()) {
    req.temperature = body.at("temperature").get<double>();
  }
  if (body.contains("max_tokens") && body.at("max_tokens").is_number_integer()) {
    req.max_tokens = body.at("max_tokens").get<int>();
  }
  if (body.contains("system")) {
    req.system = flatten_content_field(body.at("system"));
  }
  *out_stream = body.value("stream", false);

  for (const auto& msg : body.at("messages")) {
    if (!msg.is_object()) continue;
    llm::LlmMessage m;
    m.role = msg.value("role", std::string("user"));
    if (msg.contains("content") && msg.at("content").is_string()) {
      m.content = msg.at("content").get<std::string>();
    } else if (msg.contains("content") && msg.at("content").is_array()) {
      for (const auto& block : msg.at("content")) {
        if (!block.is_object()) continue;
        const std::string btype = block.value("type", std::string());
        if (btype == "text") {
          llm::ContentBlock cb;
          cb.type = llm::ContentBlockType::Text;
          cb.text = block.value("text", std::string());
          m.content += cb.text;
          m.blocks.push_back(std::move(cb));
        } else if (btype == "tool_use") {
          llm::ContentBlock cb;
          cb.type = llm::ContentBlockType::ToolUse;
          cb.id = block.value("id", std::string());
          cb.name = block.value("name", std::string());
          if (block.contains("input") && block.at("input").is_object()) {
            cb.input = block.at("input");
          }
          m.blocks.push_back(std::move(cb));
        } else if (btype == "tool_result") {
          llm::ContentBlock cb;
          cb.type = llm::ContentBlockType::ToolResult;
          cb.tool_use_id = block.value("tool_use_id", std::string());
          cb.is_error = block.value("is_error", false);
          if (block.contains("content")) {
            cb.text = flatten_content_field(block.at("content"));
          }
          m.blocks.push_back(std::move(cb));
        }
      }
    }
    req.messages.push_back(std::move(m));
  }

  if (body.contains("tools") && body.at("tools").is_array()) {
    for (const auto& tool : body.at("tools")) {
      if (!tool.is_object()) continue;
      llm::LlmTool t;
      t.name = tool.value("name", std::string());
      if (t.name.empty()) continue;
      t.description = tool.value("description", std::string());
      if (tool.contains("input_schema") && tool.at("input_schema").is_object()) {
        t.parameters = tool.at("input_schema");
      } else if (tool.contains("parameters") &&
                 tool.at("parameters").is_object()) {
        t.parameters = tool.at("parameters");
      }
      req.tools.push_back(std::move(t));
    }
  }

  *out_request = std::move(req);
  return true;
}

nlohmann::json format_openai_chat_response(
    const std::string& id, const std::string& model, const std::string& text,
    const std::vector<llm::ToolCall>& tool_calls, const llm::Usage& usage) {
  nlohmann::json message = {{"role", "assistant"}};
  if (!text.empty() || tool_calls.empty()) {
    message["content"] = text;
  } else {
    message["content"] = nullptr;
  }
  if (!tool_calls.empty()) {
    nlohmann::json calls = nlohmann::json::array();
    for (const auto& tc : tool_calls) {
      calls.push_back({
          {"id", tc.id},
          {"type", "function"},
          {"function", {{"name", tc.name}, {"arguments", tc.arguments}}},
      });
    }
    message["tool_calls"] = std::move(calls);
  }
  const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
  return {
      {"id", id},
      {"object", "chat.completion"},
      {"created", now_sec},
      {"model", model},
      {"choices",
       nlohmann::json::array({{
           {"index", 0},
           {"message", std::move(message)},
           {"finish_reason", tool_calls.empty() ? "stop" : "tool_calls"},
       }})},
      {"usage",
       {
           {"prompt_tokens", usage.input_tokens},
           {"completion_tokens", usage.output_tokens},
           {"total_tokens", usage.total_tokens()},
       }},
  };
}

nlohmann::json format_anthropic_message_response(
    const std::string& id, const std::string& model, const std::string& text,
    const std::vector<llm::ToolCall>& tool_calls, const llm::Usage& usage) {
  nlohmann::json content = nlohmann::json::array();
  if (!text.empty() || tool_calls.empty()) {
    content.push_back({{"type", "text"}, {"text", text}});
  }
  for (const auto& tc : tool_calls) {
    auto parsed = nlohmann::json::parse(tc.arguments, nullptr, false);
    content.push_back({
        {"type", "tool_use"},
        {"id", tc.id},
        {"name", tc.name},
        {"input", parsed.is_object() ? std::move(parsed)
                                     : nlohmann::json::object()},
    });
  }
  return {
      {"id", id},
      {"type", "message"},
      {"role", "assistant"},
      {"model", model},
      {"content", std::move(content)},
      {"stop_reason", tool_calls.empty() ? "end_turn" : "tool_use"},
      {"stop_sequence", nullptr},
      {"usage",
       {
           {"input_tokens", usage.input_tokens},
           {"output_tokens", usage.output_tokens},
       }},
  };
}

LlmProxyServer::LlmProxyServer(ProxyTargetResolver resolver,
                               ProxyExecutor executor)
    : resolver_(std::move(resolver)),
      executor_(executor ? std::move(executor) : default_execute) {}

LlmProxyServer::~LlmProxyServer() { stop(); }

bool LlmProxyServer::start(std::string* error) {
  if (running_.load()) {
    return true;
  }
  if (!ensure_winsock_initialized()) {
    if (error) *error = "failed to initialize sockets";
    return false;
  }

  const int port = config().port;
  NativeSocket sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock == kInvalidSocket) {
    if (error) *error = "failed to create proxy socket";
    return false;
  }

  int reuse = 1;
#ifdef _WIN32
  ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
  ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) !=
      0) {
    close_native_socket(sock);
    if (error) {
      *error = "failed to bind 127.0.0.1:" + std::to_string(port);
    }
    return false;
  }
  if (::listen(sock, 32) != 0) {
    close_native_socket(sock);
    if (error) *error = "failed to listen on proxy socket";
    return false;
  }

  sockaddr_in bound{};
#ifdef _WIN32
  int bound_len = sizeof(bound);
#else
  socklen_t bound_len = sizeof(bound);
#endif
  if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) ==
      0) {
    bound_port_.store(ntohs(bound.sin_port));
  } else {
    bound_port_.store(port);
  }

  stop_requested_.store(false);
  listen_socket_ = static_cast<std::uintptr_t>(sock);
  running_.store(true);
  accept_thread_ = std::thread(&LlmProxyServer::accept_loop, this);
  return true;
}

void LlmProxyServer::stop() {
  stop_requested_.store(true);
  const NativeSocket sock = static_cast<NativeSocket>(listen_socket_);
  listen_socket_ = static_cast<std::uintptr_t>(kInvalidSocket);
  if (sock != kInvalidSocket) {
    close_native_socket(sock);
  }
  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
  // No new clients can be accepted now. Interrupt every active handler and
  // wait for it to finish so this object can be destroyed safely.
  {
    std::unique_lock<std::mutex> lock(clients_mutex_);
    for (const auto raw : client_sockets_) {
      shutdown_native_socket(static_cast<NativeSocket>(raw));
    }
    clients_cv_.wait(lock, [this] { return active_clients_ == 0; });
    client_sockets_.clear();
  }
  running_.store(false);
  bound_port_.store(0);
}

bool LlmProxyServer::running() const { return running_.load(); }

int LlmProxyServer::bound_port() const { return bound_port_.load(); }

void LlmProxyServer::set_config(const ProxyConfig& config) {
  std::lock_guard<std::mutex> guard(mutex_);
  config_ = config;
}

ProxyConfig LlmProxyServer::config() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return config_;
}

ProxyStats LlmProxyServer::stats() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return stats_;
}

nlohmann::json LlmProxyServer::status_json() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return {
      {"running", running_.load()},
      {"bindHost", "127.0.0.1"},
      {"port", running_.load() ? bound_port_.load() : config_.port},
      {"config", config_.to_json()},
      {"stats", stats_.to_json()},
  };
}

void LlmProxyServer::accept_loop() {
  while (!stop_requested_.load()) {
    const NativeSocket listen_sock = static_cast<NativeSocket>(listen_socket_);
    if (listen_sock == kInvalidSocket) {
      break;
    }
    sockaddr_in client_addr{};
#ifdef _WIN32
    int len = sizeof(client_addr);
#else
    socklen_t len = sizeof(client_addr);
#endif
    NativeSocket client =
        ::accept(listen_sock, reinterpret_cast<sockaddr*>(&client_addr), &len);
    if (client == kInvalidSocket) {
      if (stop_requested_.load()) break;
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(clients_mutex_);
      if (active_clients_ >= kMaxConcurrentClients) {
        close_native_socket(client);
        continue;
      }
      ++active_clients_;
      client_sockets_.insert(static_cast<std::uintptr_t>(client));
    }
    std::thread([this, client] {
      handle_client(static_cast<std::uintptr_t>(client));
      {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        client_sockets_.erase(static_cast<std::uintptr_t>(client));
        --active_clients_;
        clients_cv_.notify_all();
      }
    }).detach();
  }
}

void LlmProxyServer::handle_client(std::uintptr_t client_socket) {
  SocketGuard guard(static_cast<NativeSocket>(client_socket));
  HttpRequestParsed req;
  std::string parse_err;
  if (!read_http_request(guard.sock, &req, &parse_err)) {
    send_json_response(guard.sock, 400, "Bad Request",
                       {{"error", {{"message", parse_err}}}});
    return;
  }

  if (req.method == "GET" && req.path == "/health") {
    send_json_response(guard.sock, 200, "OK", status_json());
    return;
  }

  const ProxyConfig cfg = config();
  const bool allow_openai = cfg.api_mode == ProxyApiMode::Both ||
                            cfg.api_mode == ProxyApiMode::OpenAi;
  const bool allow_anthropic = cfg.api_mode == ProxyApiMode::Both ||
                               cfg.api_mode == ProxyApiMode::Anthropic;

  if (req.method == "GET" && req.path == "/v1/models") {
    if (!allow_openai) {
      send_json_response(guard.sock, 404, "Not Found",
                         {{"error", {{"message", "OpenAI endpoint disabled"}}}});
      return;
    }
    const auto targets =
        resolver_ ? resolver_(cfg, std::string()) : std::vector<ProxyTarget>{};
    nlohmann::json data = nlohmann::json::array();
    for (const auto& t : targets) {
      if (t.model.empty()) continue;
      data.push_back({
          {"id", t.model},
          {"object", "model"},
          {"owned_by", t.provider_id},
      });
    }
    send_json_response(guard.sock, 200, "OK",
                       {{"object", "list"}, {"data", std::move(data)}});
    return;
  }

  const bool is_openai =
      req.method == "POST" && req.path == "/v1/chat/completions";
  const bool is_anthropic =
      req.method == "POST" && req.path == "/v1/messages";

  if (!is_openai && !is_anthropic) {
    send_json_response(guard.sock, 404, "Not Found",
                       {{"error", {{"message", "unknown proxy endpoint"}}}});
    return;
  }
  if ((is_openai && !allow_openai) || (is_anthropic && !allow_anthropic)) {
    send_json_response(
        guard.sock, 404, "Not Found",
        {{"error",
          {{"message", "endpoint disabled by proxy apiMode setting"}}}});
    return;
  }

  const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, false);
  if (!body.is_object()) {
    send_json_response(guard.sock, 400, "Bad Request",
                       {{"error", {{"message", "invalid JSON body"}}}});
    return;
  }

  llm::LlmRequest llm_req;
  bool stream = false;
  std::string req_err;
  const bool parsed_ok =
      is_openai
          ? parse_openai_chat_request(body, &llm_req, &stream, &req_err)
          : parse_anthropic_messages_request(body, &llm_req, &stream, &req_err);
  if (!parsed_ok) {
    send_json_response(guard.sock, 400, "Bad Request",
                       {{"error", {{"message", req_err}}}});
    return;
  }

  const std::string requested_model = llm_req.model;
  std::vector<ProxyTarget> targets =
      resolver_ ? resolver_(cfg, requested_model) : std::vector<ProxyTarget>{};
  if (targets.empty()) {
    send_json_response(
        guard.sock, 503, "Service Unavailable",
        {{"error",
          {{"message", "no usable proxy target provider configured"}}}});
    return;
  }
  if (!cfg.fallback_free && targets.size() > 1) {
    targets.resize(1);
  }

  {
    std::lock_guard<std::mutex> lk(mutex_);
    ++stats_.requests_total;
  }

  const std::string resp_id =
      next_response_id(is_openai ? "chatcmpl-ktk-" : "msg_ktk_");
  const std::string client_model =
      requested_model.empty() ? targets.front().model : requested_model;

  std::string last_error = "all proxy targets failed";
  bool succeeded = false;

  for (std::size_t idx = 0; idx < targets.size(); ++idx) {
    const ProxyTarget& target = targets[idx];
    if (idx > 0) {
      std::lock_guard<std::mutex> lk(mutex_);
      ++stats_.fallbacks_triggered;
    }

    llm::LlmRequest attempt_req = llm_req;
    if (!target.model.empty()) {
      attempt_req.model = target.model;
    }

    bool emitted_to_client = false;
    std::string collected_text;
    std::vector<llm::ToolCall> collected_calls;
    llm::Usage final_usage;
    int tool_index = 0;
    bool anthropic_text_started = false;
    int anthropic_block_index = 0;

    auto send_sse = [&](const std::string& payload) {
      if (!emitted_to_client) {
        emitted_to_client = true;
        send_sse_headers(guard.sock);
      }
      send_all(guard.sock, payload);
    };

    const llm::StreamResult res = executor_(
        target, attempt_req,
        [&](const llm::LlmEvent& ev) {
          if (!stream) {
            if (ev.type == llm::LlmEventType::TextDelta) {
              collected_text += ev.text;
            } else if (ev.type == llm::LlmEventType::ToolCall) {
              collected_calls.push_back(ev.tool_call);
            } else if (ev.type == llm::LlmEventType::Usage) {
              final_usage = ev.usage;
            }
            return;
          }

          if (is_openai) {
            if (ev.type == llm::LlmEventType::TextDelta && !ev.text.empty()) {
              const nlohmann::json chunk = {
                  {"id", resp_id},
                  {"object", "chat.completion.chunk"},
                  {"model", client_model},
                  {"choices",
                   nlohmann::json::array({{
                       {"index", 0},
                       {"delta", {{"role", "assistant"}, {"content", ev.text}}},
                       {"finish_reason", nullptr},
                   }})},
              };
              send_sse("data: " + chunk.dump() + "\n\n");
            } else if (ev.type == llm::LlmEventType::ToolCall) {
              const nlohmann::json chunk = {
                  {"id", resp_id},
                  {"object", "chat.completion.chunk"},
                  {"model", client_model},
                  {"choices",
                   nlohmann::json::array({{
                       {"index", 0},
                       {"delta",
                        {{"tool_calls",
                          nlohmann::json::array({{
                              {"index", tool_index++},
                              {"id", ev.tool_call.id},
                              {"type", "function"},
                              {"function",
                               {{"name", ev.tool_call.name},
                                {"arguments", ev.tool_call.arguments}}},
                          }})}}},
                       {"finish_reason", nullptr},
                   }})},
              };
              send_sse("data: " + chunk.dump() + "\n\n");
            } else if (ev.type == llm::LlmEventType::Usage) {
              final_usage = ev.usage;
            }
          } else {
            if (ev.type == llm::LlmEventType::TextDelta && !ev.text.empty()) {
              if (!emitted_to_client) {
                const nlohmann::json start = {
                    {"type", "message_start"},
                    {"message",
                     {{"id", resp_id},
                      {"type", "message"},
                      {"role", "assistant"},
                      {"model", client_model},
                      {"content", nlohmann::json::array()},
                      {"usage", {{"input_tokens", 0}, {"output_tokens", 0}}}}},
                };
                send_sse("event: message_start\ndata: " + start.dump() + "\n\n");
              }
              if (!anthropic_text_started) {
                anthropic_text_started = true;
                const nlohmann::json blk = {
                    {"type", "content_block_start"},
                    {"index", anthropic_block_index},
                    {"content_block", {{"type", "text"}, {"text", ""}}},
                };
                send_sse("event: content_block_start\ndata: " + blk.dump() +
                         "\n\n");
              }
              const nlohmann::json delta = {
                  {"type", "content_block_delta"},
                  {"index", anthropic_block_index},
                  {"delta", {{"type", "text_delta"}, {"text", ev.text}}},
              };
              send_sse("event: content_block_delta\ndata: " + delta.dump() +
                       "\n\n");
            } else if (ev.type == llm::LlmEventType::ToolCall) {
              if (!emitted_to_client) {
                const nlohmann::json start = {
                    {"type", "message_start"},
                    {"message",
                     {{"id", resp_id},
                      {"type", "message"},
                      {"role", "assistant"},
                      {"model", client_model},
                      {"content", nlohmann::json::array()},
                      {"usage", {{"input_tokens", 0}, {"output_tokens", 0}}}}},
                };
                send_sse("event: message_start\ndata: " + start.dump() + "\n\n");
              }
              if (anthropic_text_started) {
                send_sse("event: content_block_stop\ndata: " +
                         nlohmann::json({{"type", "content_block_stop"},
                                         {"index", anthropic_block_index++}})
                             .dump() +
                         "\n\n");
                anthropic_text_started = false;
              }
              auto parsed_args =
                  nlohmann::json::parse(ev.tool_call.arguments, nullptr, false);
              send_sse("event: content_block_start\ndata: " +
                       nlohmann::json({{"type", "content_block_start"},
                                       {"index", anthropic_block_index},
                                       {"content_block",
                                        {{"type", "tool_use"},
                                         {"id", ev.tool_call.id},
                                         {"name", ev.tool_call.name},
                                         {"input",
                                          parsed_args.is_object()
                                              ? std::move(parsed_args)
                                              : nlohmann::json::object()}}}})
                           .dump() +
                       "\n\n");
              send_sse("event: content_block_stop\ndata: " +
                       nlohmann::json({{"type", "content_block_stop"},
                                       {"index", anthropic_block_index++}})
                           .dump() +
                       "\n\n");
              collected_calls.push_back(ev.tool_call);
            } else if (ev.type == llm::LlmEventType::Usage) {
              final_usage = ev.usage;
            }
          }
        },
        [this]() { return stop_requested_.load(); });

    if (res.status == llm::StreamStatus::Completed) {
      if (final_usage.total_tokens() == 0) {
        final_usage = res.usage;
      }
      if (stream) {
        if (is_openai) {
          const nlohmann::json done_chunk = {
              {"id", resp_id},
              {"object", "chat.completion.chunk"},
              {"model", client_model},
              {"choices",
               nlohmann::json::array({{
                   {"index", 0},
                   {"delta", nlohmann::json::object()},
                   {"finish_reason",
                    tool_index > 0 ? "tool_calls" : "stop"},
               }})},
          };
          send_sse("data: " + done_chunk.dump() + "\n\n");
          send_all(guard.sock, "data: [DONE]\n\n");
        } else {
          if (!emitted_to_client) {
            send_sse("event: message_start\ndata: " +
                     nlohmann::json(
                         {{"type", "message_start"},
                          {"message",
                           {{"id", resp_id},
                            {"type", "message"},
                            {"role", "assistant"},
                            {"model", client_model},
                            {"content", nlohmann::json::array()},
                            {"usage",
                             {{"input_tokens", 0}, {"output_tokens", 0}}}}}})
                         .dump() +
                     "\n\n");
          }
          if (anthropic_text_started) {
            send_sse("event: content_block_stop\ndata: " +
                     nlohmann::json({{"type", "content_block_stop"},
                                     {"index", anthropic_block_index++}})
                         .dump() +
                     "\n\n");
          }
          send_sse("event: message_delta\ndata: " +
                   nlohmann::json(
                       {{"type", "message_delta"},
                        {"delta",
                         {{"stop_reason",
                           collected_calls.empty() ? "end_turn" : "tool_use"},
                          {"stop_sequence", nullptr}}},
                        {"usage",
                         {{"output_tokens", final_usage.output_tokens}}}})
                       .dump() +
                   "\n\n");
          send_sse("event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n");
        }
      } else {
        const nlohmann::json response_json =
            is_openai
                ? format_openai_chat_response(resp_id, client_model,
                                              collected_text, collected_calls,
                                              final_usage)
                : format_anthropic_message_response(
                      resp_id, client_model, collected_text, collected_calls,
                      final_usage);
        send_json_response(guard.sock, 200, "OK", response_json);
      }

      {
        std::lock_guard<std::mutex> lk(mutex_);
        ++stats_.requests_succeeded;
        stats_.last_provider = target.provider_id;
        stats_.last_model = attempt_req.model;
        stats_.last_error.clear();
      }
      succeeded = true;
      break;
    }

    last_error = res.error.empty() ? "upstream provider failed" : res.error;
    if (emitted_to_client) {
      // Output already started streaming to the client; cannot switch mid-stream.
      break;
    }
  }

  if (!succeeded) {
    {
      std::lock_guard<std::mutex> lk(mutex_);
      ++stats_.requests_failed;
      stats_.last_error = last_error;
    }
    send_json_response(guard.sock, 502, "Bad Gateway",
                       {{"error", {{"message", last_error}}}});
  }
}

}  // namespace kantoku::proxy
