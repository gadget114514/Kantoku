#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/mcp/mcp_client.h"
#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_server.h"
#include "core/mcp/mcp_stdio_transport.h"
#include "core/mcp/mcp_transport.h"
#include "core/rpc/rpc_dispatcher.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
namespace mcp = kantoku::mcp;
namespace rpc = kantoku::rpc;
using nlohmann::json;

fs::path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return fs::path(KANTOKU_TEST_TEMP_DIR) / "mcp-server-tests";
#else
  return fs::current_path() / "mcp-server-test-tmp";
#endif
}

int g_counter = 0;

struct Workspace {
  fs::path root;
  fs::path workspace;
  fs::path data_dir;
};

Workspace make_workspace(const std::string& name) {
  Workspace result;
  result.root = test_root() / (name + "-" + std::to_string(++g_counter));
  std::error_code code;
  fs::remove_all(result.root, code);
  result.workspace = result.root / "workspace";
  result.data_dir = result.workspace / ".kantoku";
  fs::create_directories(result.data_dir, code);
  return result;
}

rpc::RpcDispatcherOptions dispatcher_options(const Workspace& ws) {
  rpc::RpcDispatcherOptions options;
  options.workspace = ws.workspace;
  options.data_dir = ws.data_dir;
  options.model = "mock-model";
  return options;
}

// Drives McpServer one JSON-RPC message at a time.
class McpTestClient {
 public:
  explicit McpTestClient(mcp::McpServer& server) : server_(server) {}

  json call(const std::string& method,
            const json& params = json::object()) {
    const int id = ++next_id_;
    const auto response = server_.handle({{"jsonrpc", "2.0"},
                                          {"id", id},
                                          {"method", method},
                                          {"params", params}});
    CHECK(response.has_value());
    return response.value_or(json());
  }

  json call_tool(const std::string& name,
                 const json& arguments = json::object()) {
    return call("tools/call", {{"name", name}, {"arguments", arguments}});
  }

 private:
  mcp::McpServer& server_;
  int next_id_ = 0;
};

json result_of(const json& response) {
  CHECK(response.is_object());
  CHECK(!response.contains("error"));
  if (!response.is_object() || response.contains("error")) {
    std::cerr << "unexpected response: " << response.dump() << "\n";
    return json();
  }
  return response.value("result", json());
}

json structured(const json& response) {
  const json result = result_of(response);
  CHECK(result.contains("structuredContent"));
  return result.value("structuredContent", json());
}

bool is_error(const json& response) {
  const json result = result_of(response);
  return result.value("isError", false);
}

int error_code(const json& response) {
  if (!response.is_object() || !response.contains("error")) {
    return 0;
  }
  return response.at("error").value("code", 0);
}

const json* find_tool(const json& list, const std::string& name) {
  for (const auto& tool : list.at("tools")) {
    if (tool.value("name", std::string()) == name) {
      return &tool;
    }
  }
  return nullptr;
}

void test_initialize_and_tools(mcp::McpServer& server, McpTestClient& client) {
  const json initialize = result_of(client.call(
      "initialize", {{"protocolVersion", "2024-11-05"},
                     {"capabilities", json::object()},
                     {"clientInfo", {{"name", "test-client"}, {"version", "1"}}}}));
  CHECK(initialize.value("protocolVersion", std::string()) == "2024-11-05");
  CHECK(initialize.at("capabilities").contains("tools"));
  CHECK(initialize.at("serverInfo").value("name", std::string()) == "kantoku");
  CHECK(server.initialized());

  // Notifications never produce a response.
  const auto notification = server.handle(
      {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
  CHECK(!notification.has_value());

  const json list = result_of(client.call("tools/list"));
  CHECK(list.at("tools").is_array());
  const json* status = find_tool(list, "workspace_status");
  CHECK(status != nullptr);
  if (status != nullptr) {
    CHECK(status->at("annotations").value("readOnlyHint", false));
  }
  const json* create = find_tool(list, "project_create");
  CHECK(create != nullptr);
  if (create != nullptr) {
    CHECK(!create->at("annotations").value("readOnlyHint", true));
    bool title_required = false;
    for (const auto& item : create->at("inputSchema").at("required")) {
      if (item == "title") {
        title_required = true;
      }
    }
    CHECK(title_required);
  }
  CHECK(find_tool(list, "session_send") != nullptr);
  CHECK(find_tool(list, "session_read_output") != nullptr);
  CHECK(find_tool(list, "port_set") != nullptr);

  CHECK(error_code(client.call("resources/list")) == -32601);
  CHECK(error_code(client.call("tools/call", {{"name", "nope"}})) == -32602);
  const auto parse_error = server.handle_line("{not json");
  CHECK(parse_error.has_value());
  CHECK(error_code(*parse_error) == -32700);
}

void test_projects_and_sessions(mcp::McpServer& server, McpTestClient& client) {
  (void)server;
  const json created = structured(
      client.call_tool("project_create", {{"title", "Auth"},
                                          {"goal", "ship it"}}));
  const std::string project_id = created.value("id", std::string());
  CHECK(project_id.rfind("P-", 0) == 0);

  const json listed = structured(client.call_tool("project_list"));
  CHECK(listed.at("projects").size() == 1);
  const json fetched = structured(
      client.call_tool("project_get", {{"projectId", project_id}}));
  CHECK(fetched.value("title", std::string()) == "Auth");

  const json session = structured(
      client.call_tool("session_create", {{"purpose", "mcp session"},
                                          {"projectId", project_id}}));
  const std::string session_id = session.value("sessionId", std::string());
  CHECK(!session_id.empty());

  const json sessions = structured(client.call_tool("session_list"));
  CHECK(sessions.value("count", 0) >= 1);

  const json renamed = structured(
      client.call_tool("session_rename", {{"title", "mcp renamed"}}));
  CHECK(renamed.value("ok", false));
  const json renamed_get = structured(client.call_tool("session_get"));
  CHECK(renamed_get.at("session").value("title", std::string()) ==
        "mcp renamed");

  const json published = structured(client.call_tool(
      "session_publish", {{"output", {{"summary", "mcp output"}}}}));
  CHECK(published.value("ok", false));

  const json output = structured(client.call_tool("session_read_output"));
  CHECK(output.value("found", false));
  CHECK(output.at("output").value("summary", std::string()) == "mcp output");

  // Writing in.instructions through session_send.
  const json sent = structured(
      client.call_tool("session_send", {{"message", "please continue"}}));
  CHECK(sent.value("ok", false));
  CHECK(sent.at("data").value("port", std::string()) == "in.instructions");

  const json read = structured(client.call_tool(
      "session_read", {{"types", json::array({"session_input"})}}));
  CHECK(read.value("matched", 0) >= 1);
  bool found_message = false;
  for (const auto& entry : read.at("entries")) {
    if (entry.value("content", std::string())
            .find("please continue") != std::string::npos) {
      found_message = true;
    }
  }
  CHECK(found_message);

  const json ports = structured(client.call_tool("port_list"));
  CHECK(ports.at("inValues").contains("instructions"));

  const json status = structured(client.call_tool("workspace_status"));
  CHECK(status.value("sessions", 0) >= 1);
  CHECK(status.value("projects", 0) >= 1);
}

void test_approvals(McpTestClient& client, const std::string& session_id,
                    const std::string& project_id) {
  // Port writes on another Session are confirmed, then applied.
  const json port_request = structured(client.call_tool(
      "port_set", {{"sessionId", session_id},
                   {"portName", "instructions"},
                   {"portValue", "manual instruction"}}));
  CHECK(port_request.value("approvalRequired", false));
  const std::string port_approval =
      port_request.value("approvalId", std::string());
  CHECK(!port_approval.empty());
  structured(client.call_tool(
      "approval_decide",
      {{"approvalId", port_approval}, {"decision", "approved"}}));
  const json port_done = client.call_tool(
      "port_set", {{"sessionId", session_id},
                   {"portName", "instructions"},
                   {"portValue", "manual instruction"},
                   {"approvalId", port_approval}});
  CHECK(!is_error(port_done));
  const json ports = structured(client.call_tool("port_list"));
  CHECK(ports.at("inValues").contains("instructions"));

  // A confirm tool without approval is rejected and queued.
  const json requested = client.call_tool(
      "session_archive", {{"sessionId", session_id}});
  CHECK(is_error(requested));
  const json request_info = structured(requested);
  CHECK(request_info.value("approvalRequired", false));
  CHECK(request_info.value("errorClass", std::string()) ==
        "approval_required");
  const std::string approval_id =
      request_info.value("approvalId", std::string());
  CHECK(!approval_id.empty());

  // Retrying while pending does not run the tool.
  const json pending_retry = structured(client.call_tool(
      "session_archive",
      {{"sessionId", session_id}, {"approvalId", approval_id}}));
  CHECK(pending_retry.value("errorClass", std::string()) ==
        "approval_pending");

  const json approvals = structured(client.call_tool("approval_list"));
  CHECK(approvals.at("pending").size() == 1);
  CHECK(approvals.at("pending").front().value("tool", std::string()) ==
        "session_archive");

  const json decided = structured(client.call_tool(
      "approval_decide",
      {{"approvalId", approval_id}, {"decision", "approved"}}));
  CHECK(decided.value("decision", std::string()) == "approved");

  const json archived = client.call_tool(
      "session_archive",
      {{"sessionId", session_id}, {"approvalId", approval_id}});
  CHECK(!is_error(archived));
  if (!is_error(archived)) {
    CHECK(structured(archived).value("data", json::object())
              .value("status", std::string()) == "archived");
  }

  // Denied approvals do not run the tool.
  const json project_request = structured(
      client.call_tool("project_archive", {{"projectId", project_id}}));
  const std::string project_approval =
      project_request.value("approvalId", std::string());
  CHECK(!project_approval.empty());
  structured(client.call_tool(
      "approval_decide",
      {{"approvalId", project_approval}, {"decision", "denied"}}));
  const json denied_retry = client.call_tool(
      "project_archive",
      {{"projectId", project_id}, {"approvalId", project_approval}});
  CHECK(is_error(denied_retry));
  CHECK(structured(denied_retry).value("errorClass", std::string()) ==
        "approval_denied");

  // An explicit human confirmation flag also satisfies the policy.
  const json direct = client.call_tool(
      "project_archive", {{"projectId", project_id}, {"approved", true}});
  CHECK(!is_error(direct));
}

void test_serve_loop(const Workspace& ws) {
  rpc::RpcDispatcher dispatcher(dispatcher_options(ws));
  mcp::McpServer server(dispatcher);
  std::istringstream input(
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n"
      "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
      "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":"
      "{\"name\":\"workspace_status\",\"arguments\":{}}}\n"
      "not json\n");
  std::ostringstream output;
  CHECK(server.serve(input, output) == 0);

  std::vector<json> messages;
  std::istringstream lines(output.str());
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty()) {
      messages.push_back(json::parse(line, nullptr, false));
    }
  }
  // initialize + tools/list + tools/call + parse error; the notification is
  // silent.
  CHECK(messages.size() == 4);
  int parse_errors = 0;
  bool saw_status = false;
  bool saw_tools = false;
  for (const auto& message : messages) {
    if (message.contains("error") &&
        message.at("error").value("code", 0) == -32700) {
      ++parse_errors;
    }
    const int id = message.contains("id") && message.at("id").is_number()
                       ? message.at("id").get<int>()
                       : 0;
    if (id == 2 && message.contains("result") &&
        message.at("result").contains("tools")) {
      saw_tools = true;
    }
    if (id == 3 && message.contains("result") &&
        message.at("result").contains("structuredContent")) {
      saw_status = message.at("result").at("structuredContent")
                       .value("protocolVersion", std::string()) ==
                   std::string(rpc::kProtocolVersion);
    }
  }
  CHECK(parse_errors == 1);
  CHECK(saw_tools);
  CHECK(saw_status);
}

// End-to-end: the real `kantoku-cli mcp serve` process driven by the MCP
// client over the stdio transport.
void test_stdio_end_to_end(const std::string& argv0, const Workspace& ws) {
  fs::path cli;
  const fs::path dir = fs::path(argv0).parent_path();
  for (const char* name : {"kantoku-cli.exe", "kantoku-cli"}) {
    const fs::path candidate = (dir.empty() ? fs::current_path() : dir) / name;
    if (fs::exists(candidate)) {
      cli = candidate;
      break;
    }
  }
  if (cli.empty()) {
    std::cout << "skipping MCP stdio end-to-end test: kantoku-cli not found\n";
    return;
  }

  mcp::McpServerConfig config;
  config.name = "kantoku";
  config.command = cli.string();
  config.args = {"mcp", "serve", "--dir", ws.workspace.string()};

  mcp::McpClientOptions options;
  options.server_name = "kantoku";
  options.default_timeout_ms = 15000;
  mcp::McpClient client(
      options, [config]() { return std::make_unique<mcp::StdioMcpTransport>(config); });

  std::string error;
  const bool connected = client.connect(&error);
  if (!connected) {
    std::cerr << "connect failed: " << error << "\n";
  }
  CHECK(connected);
  if (!connected) {
    return;
  }

  mcp::McpRequestOptions request_options;
  std::vector<mcp::McpToolInfo> tools;
  CHECK(client.list_tools(&tools, true, request_options, nullptr));
  CHECK(std::any_of(tools.begin(), tools.end(), [](const mcp::McpToolInfo& tool) {
    return tool.name == "project_create";
  }));

  mcp::McpToolResult result;
  CHECK(client.call_tool("project_create", {{"title", "E2E project"}},
                         request_options, &result));
  CHECK(result.ok);
  CHECK(result.structured.value("id", std::string()).rfind("P-", 0) == 0);

  result = {};
  CHECK(client.call_tool("session_create", {{"purpose", "e2e session"}},
                         request_options, &result));
  CHECK(result.ok);
  const std::string session_id =
      result.structured.value("sessionId", std::string());
  CHECK(!session_id.empty());

  result = {};
  CHECK(client.call_tool("session_publish",
                         {{"output", {{"summary", "e2e output"}}}},
                         request_options, &result));
  CHECK(result.ok);

  result = {};
  CHECK(client.call_tool("session_read_output", json::object(),
                         request_options, &result));
  CHECK(result.ok);
  CHECK(result.structured.value("found", false));
  CHECK(result.structured.at("output").value("summary", std::string()) ==
        "e2e output");

  result = {};
  CHECK(client.call_tool("session_send", {{"message", "e2e instruction"}},
                         request_options, &result));
  CHECK(result.ok);
  CHECK(result.structured.at("data").value("port", std::string()) ==
        "in.instructions");

  // A write tool requiring approval is refused until approved.
  result = {};
  CHECK(!client.call_tool("session_archive", json::object(), request_options,
                          &result));
  CHECK(result.is_error);
  const std::string approval_id =
      result.structured.value("approvalId", std::string());
  CHECK(!approval_id.empty());

  result = {};
  CHECK(client.call_tool("approval_decide",
                         {{"approvalId", approval_id},
                          {"decision", "approved"}},
                         request_options, &result));
  CHECK(result.ok);

  result = {};
  CHECK(client.call_tool("session_archive", {{"approvalId", approval_id}},
                         request_options, &result));
  CHECK(result.ok);

  client.close();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  _set_error_mode(_OUT_TO_STDERR);
#endif
  try {
    {
      const Workspace ws = make_workspace("basic");
      rpc::RpcDispatcher dispatcher(dispatcher_options(ws));
      mcp::McpServer server(dispatcher);
      McpTestClient client(server);

      test_initialize_and_tools(server, client);
      test_projects_and_sessions(server, client);

      const json sessions = structured(client.call_tool("session_list"));
      const std::string session_id =
          sessions.at("sessions").front().value("sessionId", std::string());
      const json projects = structured(client.call_tool("project_list"));
      const std::string project_id =
          projects.at("projects").front().value("id", std::string());
      test_approvals(client, session_id, project_id);
    }

    test_serve_loop(make_workspace("serve-loop"));
    test_stdio_end_to_end(argc > 0 ? argv[0] : "",
                          make_workspace("stdio-e2e"));
  } catch (const std::exception& error) {
    std::cerr << "EXCEPTION: " << error.what() << "\n";
    return 1;
  }

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " MCP server test check(s) failed\n";
    return 1;
  }
  std::cout << "All MCP server tests passed\n";
  return 0;
}
