#ifdef _WIN32
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/mcp/mcp_client.h"
#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_http_transport.h"
#include "core/mcp/mcp_manager.h"
#include "core/mcp/mcp_pipe_transport.h"
#include "core/mcp/mcp_tools.h"
#include "core/mcp/mcp_types.h"
#include "core/tools/tool_registry.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace std::chrono_literals;
using kantoku::mcp::ApprovalDecision;
using kantoku::mcp::McpCallOptions;
using kantoku::mcp::McpClient;
using kantoku::mcp::McpClientOptions;
using kantoku::mcp::McpError;
using kantoku::mcp::McpErrorClass;
using kantoku::mcp::McpExposedTool;
using kantoku::mcp::McpManager;
using kantoku::mcp::McpManagerOptions;
using kantoku::mcp::McpProjectionOptions;
using kantoku::mcp::McpRequestOptions;
using kantoku::mcp::McpServerConfig;
using kantoku::mcp::McpServerStatus;
using kantoku::mcp::McpToolInfo;
using kantoku::mcp::McpToolResult;
using kantoku::mcp::NamedPipeMcpTransport;
using kantoku::mcp::WorkspaceTrustStore;

int g_counter = 0;
std::string g_mock_server;

std::string current_process_id() {
#ifdef _WIN32
  return std::to_string(GetCurrentProcessId());
#else
  return std::to_string(getpid());
#endif
}

fs::path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return fs::path(KANTOKU_TEST_TEMP_DIR);
#else
  return fs::current_path() / "test-tmp";
#endif
}

fs::path unique_dir(const std::string& name) {
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path directory =
      test_root() / "mcp-tests" /
      (name + "-" + std::to_string(++g_counter) + "-" +
       std::to_string(stamp));
  std::error_code code;
  fs::remove_all(directory, code);
  fs::create_directories(directory, code);
  return directory;
}

void write_file(const fs::path& path, const std::string& content) {
  std::error_code code;
  fs::create_directories(path.parent_path(), code);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(stream)),
                     std::istreambuf_iterator<char>());
}

bool wait_for(const std::function<bool()>& predicate,
              std::chrono::milliseconds timeout = 8000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(20ms);
  }
  return predicate();
}

std::size_t count_occurrences(const fs::path& path, const std::string& needle) {
  const std::string text = read_file(path);
  std::size_t count = 0;
  std::size_t pos = 0;
  while ((pos = text.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

const McpExposedTool* find_tool(const std::vector<McpExposedTool>& tools,
                                const std::string& name) {
  for (const auto& tool : tools) {
    if (tool.name() == name) {
      return &tool;
    }
  }
  return nullptr;
}

bool has_header(const kantoku::platform::HttpRequest& request,
                const std::string& name, const std::string& value = {}) {
  for (const auto& [key, header_value] : request.headers) {
    if (key == name && (value.empty() || header_value == value)) {
      return true;
    }
  }
  return false;
}

std::string mock_server_path(const char* argv0) {
  std::vector<fs::path> candidates;
  std::error_code code;
  const fs::path self = fs::absolute(fs::path(argv0), code);
  std::vector<std::string> names{"kantoku_mcp_mock_server.exe"};
#ifndef _WIN32
  names.push_back("kantoku_mcp_mock_server");
#endif
  for (const auto& name : names) {
    candidates.push_back(self.parent_path() / name);
    candidates.push_back(fs::current_path() / name);
    candidates.push_back(fs::current_path() / "Debug" / name);
  }
  for (const auto& candidate : candidates) {
    if (fs::exists(candidate, code)) {
      return candidate.string();
    }
  }
  return {};
}

void test_config_loading() {
  const fs::path root = unique_dir("config");
  const fs::path user = root / "user";
  const fs::path workspace = root / "workspace";
  fs::create_directories(user);
  fs::create_directories(workspace / ".kantoku");

  kantoku_test::set_env("MCP_TEST_TOKEN", "s3cret-value");

  write_file(user / "mcp.json",
             json{{"mcpServers",
                   {{"good",
                     {{"command", "mock-server.exe"},
                      {"args", {"--flag"}},
                      {"env",
                       {{"API_TOKEN", "${MCP_TEST_TOKEN}"},
                        {"PLAIN", "value"}}}}},
                    {"bad_secret",
                     {{"command", "x.exe"},
                      {"env", {{"API_KEY", "sk-1234567890abcdef1234"}}}}},
                    {"http",
                     {{"url", "https://example.invalid/mcp"},
                      {"headers",
                       {{"Authorization", "Bearer ${MCP_TEST_TOKEN}"}}}}}}}}
                 .dump(2));
  write_file(workspace / ".kantoku" / "mcp.json",
             json{{"mcpServers",
                   {{"ws", {{"command", "ws.exe"}}}}}}
                 .dump(2));

  auto untrusted = kantoku::mcp::load_mcp_config(user, workspace, false);
  CHECK_EQ(untrusted.servers.size(), std::size_t{2});
  CHECK(untrusted.find("ws") == nullptr);
  CHECK(!untrusted.warnings.empty());
  CHECK(!untrusted.errors.empty());

  auto trusted = kantoku::mcp::load_mcp_config(user, workspace, true);
  CHECK_EQ(trusted.servers.size(), std::size_t{3});
  const McpServerConfig* ws = trusted.find("ws");
  CHECK(ws != nullptr);
  CHECK(ws != nullptr && ws->from_workspace);

  const McpServerConfig* good = trusted.find("good");
  CHECK(good != nullptr);
  if (good != nullptr) {
    bool found_token = false;
    bool found_plain = false;
    for (const auto& [key, value] : good->env) {
      if (key == "API_TOKEN") {
        found_token = value == "s3cret-value";
      } else if (key == "PLAIN") {
        found_plain = value == "value";
      }
    }
    CHECK(found_token);
    CHECK(found_plain);
  }

  const McpServerConfig* http = trusted.find("http");
  CHECK(http != nullptr);
  if (http != nullptr && !http->headers.empty()) {
    CHECK_EQ(http->headers.front().second, std::string("Bearer s3cret-value"));
  }

  WorkspaceTrustStore trust_store(user);
  CHECK(!trust_store.is_trusted(workspace));
  CHECK(trust_store.set_trusted(workspace, true));
  CHECK(trust_store.is_trusted(workspace));
  CHECK(trust_store.set_trusted(workspace, false));
  CHECK(!trust_store.is_trusted(workspace));

  // McpManager reloads the workspace config immediately when trust changes.
  {
    McpManagerOptions manager_options;
    manager_options.user_config_dir = user;
    manager_options.workspace = workspace;
    McpManager manager(manager_options);
    CHECK_EQ(manager.servers().size(), std::size_t{2});
    std::string enable_error;
    CHECK(!manager.enable("ws", &enable_error));
    CHECK(enable_error.find("not trusted") != std::string::npos);
    CHECK(!manager.workspace_trusted());

    CHECK(trust_store.set_trusted(workspace, true));
    manager.reload_config();
    CHECK_EQ(manager.servers().size(), std::size_t{3});
    CHECK(manager.workspace_trusted());

    CHECK(trust_store.set_trusted(workspace, false));
    manager.reload_config();
    CHECK_EQ(manager.servers().size(), std::size_t{2});
    CHECK(!manager.workspace_trusted());
  }

  // Trust must not overwrite the workspace pin/recent registry, which shares
  // the config directory.
  {
    const fs::path registry_path = user / "workspaces.json";
    {
      std::ofstream out(registry_path, std::ios::binary | std::ios::trunc);
      out << json({{"workspaces",
                    json::array({{{"path", "C:/pinned"},
                                  {"pinned", true},
                                  {"pinOrder", 1}}})}})
                 .dump(2);
    }
    CHECK(trust_store.set_trusted(workspace, true));
    std::ifstream in(registry_path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    const json registry = json::parse(buffer.str(), nullptr, false);
    CHECK(registry.is_object());
    CHECK(registry.contains("workspaces"));
    CHECK_EQ(registry.at("workspaces").size(), std::size_t{1});
    CHECK(fs::exists(user / "workspace-trust.json"));
    CHECK(trust_store.is_trusted(workspace));
  }
}

void test_projection_and_errors() {
  CHECK(kantoku::mcp::clamp_timeout_ms(0) ==
        kantoku::mcp::kDefaultToolTimeoutMs);
  CHECK(kantoku::mcp::clamp_timeout_ms(999999999) ==
        kantoku::mcp::kMaxToolTimeoutMs);

  McpToolResult raw;
  std::string text;
  for (int i = 0; i < 400; ++i) {
    text += "line " + std::to_string(i) + " abcdefghijklmnopqrstuvwxyz\n";
  }
  raw.text = text;
  McpProjectionOptions projection;
  projection.max_bytes = 300;
  const McpToolResult projected =
      kantoku::mcp::project_mcp_result(raw, projection);
  CHECK(projected.truncated);
  CHECK(projected.text.size() <= 300);

  McpToolResult structured;
  structured.text = R"({"id":"T-1","state":"done","extra":"ignored"})";
  structured.structured =
      json{{"id", "T-1"}, {"state", "done"}, {"extra", "ignored"}};
  McpProjectionOptions fields;
  fields.fields = {"id", "state"};
  fields.max_bytes = 4096;
  const McpToolResult field_projected =
      kantoku::mcp::project_mcp_result(structured, fields);
  CHECK(field_projected.json_projected);
  const json parsed = json::parse(field_projected.text);
  CHECK(parsed.contains("id"));
  CHECK(parsed.contains("state"));
  CHECK(!parsed.contains("extra"));

  const McpError method_not_found = kantoku::mcp::normalize_rpc_error(
      {{"code", -32601}, {"message", "method not found"}});
  CHECK(method_not_found.error_class == McpErrorClass::Protocol);
  const McpError server_error = kantoku::mcp::normalize_rpc_error(
      {{"code", -32000}, {"message", "server exploded"}});
  CHECK(server_error.error_class == McpErrorClass::Server);
  CHECK(!server_error.next_actions.empty());
}

void test_stdio_manager() {
  const fs::path root = unique_dir("stdio");
  const fs::path user = root / "user";
  const fs::path data = root / "data";
  const fs::path pid_log = root / "pid.txt";
  const fs::path cancel_log = root / "cancel.jsonl";
  const fs::path crash_marker = root / "crash.marker";
  fs::create_directories(user);
  fs::create_directories(data / "logs");

  write_file(
      user / "mcp.json",
      json{{"mcpServers",
            {{"mock",
              {{"command", g_mock_server},
               {"args",
                {"--pid-log", pid_log.string(), "--cancel-log",
                 cancel_log.string(), "--crash-marker",
                 crash_marker.string()}},
               {"description", "Mock MCP server"},
               {"toolTimeouts", {{"slow", 5}}}}}}}}
          .dump(2));

  int approval_calls = 0;
  bool approve = true;
  McpManagerOptions options;
  options.user_config_dir = user;
  options.workspace = root / "workspace";
  options.data_dir = data;
  options.approval_handler = [&](const McpToolInfo&, const json&) {
    ++approval_calls;
    return approve;
  };
  McpManager manager(std::move(options));
  CHECK_EQ(manager.servers().size(), std::size_t{1});
  CHECK(manager.expanded_tools().empty());

  std::string error;
  if (!manager.enable("mock", &error)) {
    std::cerr << "enable failed: " << error << "\n";
  }
  CHECK(manager.enable("mock", &error));

  std::vector<McpServerStatus> statuses = manager.statuses();
  CHECK_EQ(statuses.size(), std::size_t{1});
  CHECK(statuses.front().connected);
  CHECK(statuses.front().enabled);
  const unsigned int pid = statuses.front().process_id;
  CHECK(pid > 0);

  std::vector<McpExposedTool> tools = manager.expanded_tools();
  const McpExposedTool* echo = find_tool(tools, "echo");
  const McpExposedTool* slow = find_tool(tools, "slow");
  CHECK(echo != nullptr);
  CHECK(slow != nullptr);
  CHECK(echo != nullptr && echo->approval == ApprovalDecision::Allow);
  CHECK(slow != nullptr && slow->approval == ApprovalDecision::Confirm);

  McpToolResult result =
      manager.call_tool("mock", "echo", json{{"hello", "world"}});
  CHECK(result.ok);
  CHECK(result.text.find("hello") != std::string::npos);

  int progress_events = 0;
  McpCallOptions slow_call;
  slow_call.timeout_ms = 5000;
  slow_call.on_progress = [&](const json&) { ++progress_events; };
  result = manager.call_tool("mock", "slow",
                             json{{"durationMs", 300}, {"steps", 3}},
                             slow_call);
  CHECK(result.ok);
  CHECK(progress_events >= 2);
  CHECK(result.text.find("slow complete") != std::string::npos);

  // The stdio child process is resident across enable/disable.
  CHECK(manager.disable("mock"));
  CHECK(manager.expanded_tools().empty());
  statuses = manager.statuses();
  CHECK_EQ(statuses.front().process_id, pid);
  CHECK(statuses.front().connected);
  CHECK(manager.enable("mock"));
  statuses = manager.statuses();
  CHECK_EQ(statuses.front().process_id, pid);

  // tools/list cache invalidation through notifications/tools/list_changed.
  CHECK(find_tool(manager.expanded_tools(), "echo_extra") == nullptr);
  result = manager.call_tool("mock", "list_changed", json::object());
  CHECK(result.ok);
  CHECK(wait_for([&] {
    return find_tool(manager.expanded_tools(), "echo_extra") != nullptr;
  }));

  // Output projection: byte cap plus full log on disk.
  McpCallOptions big;
  big.max_bytes = 400;
  result = manager.call_tool("mock", "big_output", json::object(), big);
  CHECK(result.ok);
  CHECK(result.truncated);
  CHECK(result.text.size() <= 400);
  CHECK(!result.full_log_path.empty());
  if (!result.full_log_path.empty()) {
    const fs::path full_path =
        kantoku::platform::path_from_utf8(result.full_log_path);
    CHECK(fs::exists(full_path));
    CHECK(read_file(full_path).size() > 10000);
  }

  // Field projection.
  McpCallOptions fields;
  fields.fields = {"id", "state"};
  result = manager.call_tool("mock", "structured", json::object(), fields);
  CHECK(result.ok);
  CHECK(result.json_projected);
  const json projected = json::parse(result.text);
  CHECK(projected.contains("id"));
  CHECK(!projected.contains("extra"));

  // Tool errors are normalized.
  result = manager.call_tool("mock", "fail", json::object());
  CHECK(!result.ok);
  CHECK(result.error.error_class == McpErrorClass::Tool);

  // Approval policy can deny.
  approve = false;
  result = manager.call_tool("mock", "slow",
                             json{{"durationMs", 50}, {"steps", 1}});
  CHECK(!result.ok);
  CHECK(result.error.error_class == McpErrorClass::ApprovalDenied);
  approve = true;
  CHECK(approval_calls > 0);

  // Timeout sends notifications/cancelled.
  McpCallOptions timeout_call;
  timeout_call.timeout_ms = 150;
  result = manager.call_tool("mock", "slow",
                             json{{"durationMs", 5000}, {"steps", 10}},
                             timeout_call);
  CHECK(!result.ok);
  CHECK(result.error.error_class == McpErrorClass::Timeout);
  CHECK(wait_for([&] {
    return count_occurrences(cancel_log, "notifications/cancelled") >= 1;
  }));

  // Cooperative cancellation.
  const auto start = std::chrono::steady_clock::now();
  McpCallOptions cancel_call;
  cancel_call.timeout_ms = 5000;
  cancel_call.is_cancelled = [&] {
    return std::chrono::steady_clock::now() - start > 150ms;
  };
  result = manager.call_tool("mock", "slow",
                             json{{"durationMs", 5000}, {"steps", 10}},
                             cancel_call);
  CHECK(!result.ok);
  CHECK(result.error.error_class == McpErrorClass::Cancelled);
  CHECK(wait_for([&] {
    return count_occurrences(cancel_log, "notifications/cancelled") >= 2;
  }));

  // Transport failure triggers a reconnect and a retry.
  result = manager.call_tool("mock", "crash_once", json::object());
  CHECK(result.ok);
  CHECK(result.text.find("recovered") != std::string::npos);

  // mcp and the expanded tool definitions integrate with the registry.
  kantoku::tools::ToolRegistry registry;
  kantoku::mcp::register_mcp_tools(registry, manager);
  CHECK(registry.find("mcp") != nullptr);
  CHECK(registry.find("mcp__mock__echo") != nullptr);
  CHECK(registry.find("mcp")->allow_in_plan);
  CHECK(registry.find("mcp__mock__echo")->allow_in_plan);
  kantoku::tools::ToolContext context;
  kantoku::tools::ToolResult tool_result =
      registry.invoke("mcp__mock__echo", json{{"via", "registry"}}, context);
  CHECK(tool_result.ok);
  CHECK(tool_result.content.find("registry") != std::string::npos);

  // Plan mode: read-only MCP tools and action=list work; state mutations are
  // rejected at invocation time.
  kantoku::tools::ToolContext plan_context = context;
  plan_context.plan_mode = true;
  CHECK(registry.invoke("mcp__mock__echo", json{{"via", "plan"}}, plan_context)
            .ok);
  CHECK(registry.invoke("mcp", json{{"action", "list"}}, plan_context).ok);
  const kantoku::tools::ToolResult plan_blocked = registry.invoke(
      "mcp", json{{"action", "disable"}, {"server", "mock"}}, plan_context);
  CHECK(!plan_blocked.ok);
  CHECK_EQ(plan_blocked.error_class, std::string("permission_denied"));
  CHECK(manager.is_enabled("mock"));

  CHECK(manager.disable("mock"));
  tool_result = registry.invoke(
      "mcp", json{{"action", "enable"}, {"server", "mock"}}, context);
  CHECK(tool_result.ok);
  CHECK(manager.is_enabled("mock"));

  manager.disable("mock");
}

class FakeHttpClient : public kantoku::platform::IHttpClient {
 public:
  struct State {
    std::mutex mutex;
    std::vector<kantoku::platform::HttpRequest> requests;
  };

  explicit FakeHttpClient(std::shared_ptr<State> state)
      : state_(std::move(state)) {}

  kantoku::platform::HttpResponse send(
      const kantoku::platform::HttpRequest& request) override {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->requests.push_back(request);
    }

    kantoku::platform::HttpResponse response;
    const json body = json::parse(request.body);
    if (body.contains("id") && body.value("method", "") == "initialize") {
      response.status_code = 200;
      response.headers =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
          "Mcp-Session-Id: sess-42\r\n";
      response.body =
          json{{"jsonrpc", "2.0"},
               {"id", body.at("id")},
               {"result",
                {{"protocolVersion", "2024-11-05"},
                 {"capabilities", json::object()},
                 {"serverInfo",
                  {{"name", "http-mock"}, {"version", "1.0"}}}}}}
              .dump();
    } else if (body.contains("id") &&
               body.value("method", "") == "tools/list") {
      response.status_code = 200;
      response.headers =
          "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n";
      const json message = {
          {"jsonrpc", "2.0"},
          {"id", body.at("id")},
          {"result",
           {{"tools",
             json::array({{{"name", "http_tool"},
                           {"description", "http tool"},
                           {"inputSchema", {{"type", "object"}}},
                           {"annotations", {{"readOnlyHint", true}}}}})}}}};
      response.body = "event: message\ndata: " + message.dump() + "\n\n";
    } else {
      response.status_code = 202;
      response.headers = "HTTP/1.1 202 Accepted\r\n\r\n";
    }
    return response;
  }

 private:
  std::shared_ptr<State> state_;
};

void test_http_transport() {
  auto state = std::make_shared<FakeHttpClient::State>();
  kantoku::mcp::HttpMcpTransportOptions http_options;
  http_options.url = "https://example.test/mcp";
  http_options.headers = {{"Authorization", "Bearer test"}};

  McpClientOptions client_options;
  client_options.server_name = "http";
  McpClient client(
      client_options, [state, http_options] {
        return std::make_unique<kantoku::mcp::HttpMcpTransport>(
            http_options, std::make_unique<FakeHttpClient>(state));
      });

  std::string error;
  if (!client.connect(&error)) {
    std::cerr << "http connect failed: " << error << "\n";
  }
  CHECK(client.connect(&error));

  std::vector<McpToolInfo> tools;
  McpError mcp_error;
  McpRequestOptions request;
  CHECK(client.list_tools(&tools, false, request, &mcp_error));
  CHECK_EQ(tools.size(), std::size_t{1});
  CHECK_EQ(tools.front().name, std::string("http_tool"));

  std::vector<kantoku::platform::HttpRequest> requests;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    requests = state->requests;
  }
  CHECK_EQ(requests.size(), std::size_t{3});
  if (requests.size() >= 3) {
    CHECK(has_header(requests[0], "Authorization", "Bearer test"));
    CHECK_EQ(requests[0].method, std::string("POST"));
    CHECK(has_header(requests[2], "Mcp-Session-Id", "sess-42"));
  }
  client.close();
}

#ifdef _WIN32

void test_raw_named_pipe() {
  const std::string pipe_name =
      "kantoku-raw-" + std::to_string(GetCurrentProcessId()) + "-" +
      std::to_string(++g_counter);
  const std::wstring wide_name =
      L"\\\\.\\pipe\\" + kantoku::platform::utf8_to_wide(pipe_name);
  std::atomic<bool> server_ready{false};
  std::thread server([&] {
    HANDLE pipe = CreateNamedPipeW(
        wide_name.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0,
        nullptr);
    server_ready.store(true);
    if (pipe == INVALID_HANDLE_VALUE) {
      return;
    }
    if (!ConnectNamedPipe(pipe, nullptr) &&
        GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      return;
    }
    char buffer[256];
    DWORD read = 0;
    if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr)) {
      const char response[] = "world\n";
      DWORD written = 0;
      WriteFile(pipe, response, 6, &written, nullptr);
    }
    CloseHandle(pipe);
  });

  std::string error;
  CHECK(wait_for([&] { return server_ready.load(); }));
  auto stream = kantoku::platform::connect_named_pipe(pipe_name, 5000, &error);
  CHECK(stream != nullptr);
  if (stream) {
    CHECK(stream->write("hello\n", &error));
    char buffer[256];
    const int read = stream->read(buffer, sizeof(buffer), &error);
    CHECK_EQ(read, 6);
    stream->close();
  }
  server.join();
}

void test_named_pipe_transport() {
  const std::string pipe_name =
      "kantoku-test-" + std::to_string(GetCurrentProcessId()) + "-" +
      std::to_string(++g_counter);
  const std::wstring wide_name =
      L"\\\\.\\pipe\\" + kantoku::platform::utf8_to_wide(pipe_name);

  std::atomic<bool> server_ready{false};
  std::atomic<bool> server_done{false};
  std::thread server([&] {
    HANDLE pipe = CreateNamedPipeW(
        wide_name.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0,
        nullptr);
    server_ready.store(true);
    if (pipe == INVALID_HANDLE_VALUE) {
      return;
    }
    const BOOL connected = ConnectNamedPipe(pipe, nullptr);
    if (!connected && GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      return;
    }
    std::string buffer;
    char chunk[4096];
    while (true) {
      DWORD read = 0;
      if (!ReadFile(pipe, chunk, sizeof(chunk), &read, nullptr) || read == 0) {
        break;
      }
      buffer.append(chunk, read);
      std::size_t newline = 0;
      while ((newline = buffer.find('\n')) != std::string::npos) {
        std::string line = buffer.substr(0, newline);
        buffer.erase(0, newline + 1);
        if (line.empty()) {
          continue;
        }
        json message;
        try {
          message = json::parse(line);
        } catch (const json::exception&) {
          continue;
        }
        if (!message.contains("id")) {
          continue;
        }
        json response = {{"jsonrpc", "2.0"}, {"id", message.at("id")}};
        const std::string method = message.value("method", "");
        if (method == "initialize") {
          response["result"] = {
              {"protocolVersion", "2024-11-05"},
              {"capabilities", {{"tools", json::object()}}},
              {"serverInfo", {{"name", "pipe-mock"}, {"version", "1.0"}}}};
        } else if (method == "tools/list") {
          response["result"] = {
              {"tools",
               json::array({{{"name", "pipe_echo"},
                             {"description", "pipe tool"},
                             {"inputSchema", {{"type", "object"}}},
                             {"annotations", {{"readOnlyHint", true}}}}})}};
        } else {
          response["error"] = {
              {"code", -32601}, {"message", "method not found"}};
        }
        const std::string encoded = response.dump() + "\n";
        DWORD written = 0;
        WriteFile(pipe, encoded.data(),
                  static_cast<DWORD>(encoded.size()), &written, nullptr);
      }
    }
    CloseHandle(pipe);
    server_done.store(true);
  });

  CHECK(wait_for([&] { return server_ready.load(); }));
  {
    McpClientOptions options;
    options.server_name = "pipe";
    McpClient client(options, [pipe_name] {
      return std::make_unique<NamedPipeMcpTransport>(pipe_name, 5000);
    });
    std::string error;
    if (!client.connect(&error)) {
      std::cerr << "pipe connect failed: " << error << "\n";
    }
    CHECK(client.connect(&error));
    std::vector<McpToolInfo> tools;
    McpError mcp_error;
    McpRequestOptions request;
    CHECK(client.list_tools(&tools, false, request, &mcp_error));
    CHECK_EQ(tools.size(), std::size_t{1});
    CHECK_EQ(tools.front().name, std::string("pipe_echo"));
    client.close();
  }
  server.join();
  CHECK(server_done.load());
}

#else  // !_WIN32

void test_raw_named_pipe() {
  const fs::path socket_path = unique_dir("raw-pipe") / "pipe.sock";
  std::atomic<bool> server_ready{false};
  std::thread server([&] {
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) {
      return;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::string path_text = socket_path.string();
    if (path_text.size() >= sizeof(address.sun_path)) {
      ::close(listener);
      return;
    }
    std::memcpy(address.sun_path, path_text.c_str(), path_text.size() + 1);
    ::unlink(path_text.c_str());
    if (::bind(listener, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) != 0 ||
        ::listen(listener, 1) != 0) {
      ::close(listener);
      return;
    }
    server_ready.store(true);
    const int client = ::accept(listener, nullptr, nullptr);
    if (client >= 0) {
      char buffer[256];
      const ssize_t count = ::read(client, buffer, sizeof(buffer));
      if (count > 0) {
        const char response[] = "world\n";
        const ssize_t ignored = ::write(client, response, 6);
        (void)ignored;
      }
      ::close(client);
    }
    ::close(listener);
    ::unlink(path_text.c_str());
  });

  std::string error;
  CHECK(wait_for([&] { return server_ready.load(); }));
  auto stream = kantoku::platform::connect_named_pipe(socket_path.string(),
                                                     5000, &error);
  CHECK(stream != nullptr);
  if (stream) {
    CHECK(stream->write("hello\n", &error));
    char buffer[256];
    const int read = stream->read(buffer, sizeof(buffer), &error);
    CHECK_EQ(read, 6);
    stream->close();
  }
  server.join();
}

void test_named_pipe_transport() {
  const fs::path socket_path = unique_dir("pipe-transport") / "pipe.sock";
  std::atomic<bool> server_ready{false};
  std::atomic<bool> server_done{false};
  std::thread server([&] {
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) {
      return;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::string path_text = socket_path.string();
    if (path_text.size() >= sizeof(address.sun_path)) {
      ::close(listener);
      return;
    }
    std::memcpy(address.sun_path, path_text.c_str(), path_text.size() + 1);
    ::unlink(path_text.c_str());
    if (::bind(listener, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) != 0 ||
        ::listen(listener, 1) != 0) {
      ::close(listener);
      return;
    }
    server_ready.store(true);
    const int client = ::accept(listener, nullptr, nullptr);
    if (client >= 0) {
      std::string buffer;
      char chunk[4096];
      while (true) {
        const ssize_t count = ::read(client, chunk, sizeof(chunk));
        if (count <= 0) {
          break;
        }
        buffer.append(chunk, static_cast<std::size_t>(count));
        std::size_t newline = 0;
        while ((newline = buffer.find('\n')) != std::string::npos) {
          std::string line = buffer.substr(0, newline);
          buffer.erase(0, newline + 1);
          if (line.empty()) {
            continue;
          }
          json message;
          try {
            message = json::parse(line);
          } catch (const json::exception&) {
            continue;
          }
          if (!message.contains("id")) {
            continue;
          }
          json response = {{"jsonrpc", "2.0"}, {"id", message.at("id")}};
          const std::string method = message.value("method", "");
          if (method == "initialize") {
            response["result"] = {
                {"protocolVersion", "2024-11-05"},
                {"capabilities", {{"tools", json::object()}}},
                {"serverInfo", {{"name", "pipe-mock"}, {"version", "1.0"}}}};
          } else if (method == "tools/list") {
            response["result"] = {
                {"tools",
                 json::array({{{"name", "pipe_echo"},
                               {"description", "pipe tool"},
                               {"inputSchema", {{"type", "object"}}},
                               {"annotations", {{"readOnlyHint", true}}}}})}};
          } else {
            response["error"] = {
                {"code", -32601}, {"message", "method not found"}};
          }
          const std::string encoded = response.dump() + "\n";
          const ssize_t ignored =
              ::write(client, encoded.data(), encoded.size());
          (void)ignored;
        }
      }
      ::close(client);
    }
    ::close(listener);
    ::unlink(path_text.c_str());
    server_done.store(true);
  });

  CHECK(wait_for([&] { return server_ready.load(); }));
  {
    McpClientOptions options;
    options.server_name = "pipe";
    McpClient client(options, [&socket_path] {
      return std::make_unique<NamedPipeMcpTransport>(socket_path.string(),
                                                     5000);
    });
    std::string error;
    if (!client.connect(&error)) {
      std::cerr << "pipe connect failed: " << error << "\n";
    }
    CHECK(client.connect(&error));
    std::vector<McpToolInfo> tools;
    McpError mcp_error;
    McpRequestOptions request;
    CHECK(client.list_tools(&tools, false, request, &mcp_error));
    CHECK_EQ(tools.size(), std::size_t{1});
    CHECK_EQ(tools.front().name, std::string("pipe_echo"));
    client.close();
  }
  server.join();
  CHECK(server_done.load());
}

#endif  // _WIN32

}  // namespace

int main(int argc, char** argv) {
  g_mock_server = mock_server_path(argc > 0 ? argv[0] : "kantoku_mcp_tests.exe");
  if (g_mock_server.empty()) {
    std::cerr << "mock MCP server executable not found\n";
    return 1;
  }

  test_config_loading();
  test_projection_and_errors();
  test_stdio_manager();
  test_http_transport();
  test_raw_named_pipe();
  test_named_pipe_transport();

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " MCP test check(s) failed\n";
    return 1;
  }
  std::cout << "All MCP tests passed\n";
  return 0;
}
