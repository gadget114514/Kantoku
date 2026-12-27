#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/agent/agent_loop.h"
#include "core/exec/process.h"
#include "core/harness/harness_registry.h"
#include "core/llm/provider.h"
#include "core/rpc/pty_host.h"
#include "core/rpc/rpc_agent.h"
#include "core/rpc/rpc_catalog.h"
#include "core/rpc/rpc_dispatcher.h"
#include "core/rpc/rpc_protocol.h"
#include "core/rpc/rpc_server.h"
#include "core/rpc/rpc_util.h"
#include "core/session/session.h"
#include "core/supervisor/runtime.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/tool_registry.h"
#include "core/tools/session_tools.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
namespace agent = kantoku::agent;
namespace llm = kantoku::llm;
namespace rpc = kantoku::rpc;
using nlohmann::json;

fs::path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return fs::path(KANTOKU_TEST_TEMP_DIR) / "rpc-tests";
#else
  return fs::current_path() / "rpc-test-tmp";
#endif
}

int g_counter = 0;

fs::path fresh_root(const std::string& name) {
  const fs::path dir =
      test_root() / (name + "-" + std::to_string(++g_counter));
  std::error_code code;
  fs::remove_all(dir, code);
  fs::create_directories(dir, code);
  return dir;
}

struct Workspace {
  fs::path root;
  fs::path workspace;
  fs::path data_dir;
};

Workspace make_workspace(const std::string& name) {
  Workspace result;
  result.root = fresh_root(name);
  result.workspace = result.root / "workspace";
  result.data_dir = result.workspace / ".kantoku";
  std::error_code code;
  fs::create_directories(result.data_dir, code);
  return result;
}

void set_env_value(const std::string& name, const std::string& value) {
#ifdef _WIN32
  _putenv_s(name.c_str(), value.c_str());
#else
  setenv(name.c_str(), value.c_str(), 1);
#endif
}

void clear_env_value(const std::string& name) {
#ifdef _WIN32
  _putenv_s(name.c_str(), "");
#else
  unsetenv(name.c_str());
#endif
}

// Restores an environment variable when it goes out of scope.
struct EnvRestore {
  explicit EnvRestore(std::string variable)
      : name(std::move(variable)),
        old(kantoku::platform::get_env(name)) {}
  ~EnvRestore() {
    if (old.has_value()) {
      set_env_value(name, *old);
    } else {
      clear_env_value(name);
    }
  }
  std::string name;
  std::optional<std::string> old;
};

rpc::RpcDispatcherOptions dispatcher_options(const Workspace& ws) {
  rpc::RpcDispatcherOptions options;
  options.workspace = ws.workspace;
  options.data_dir = ws.data_dir;
  options.model = "mock-model";
  return options;
}

// Drives the real JSONL server one line at a time and captures every message
// written to the output stream.
class RpcClient {
 public:
  explicit RpcClient(rpc::RpcDispatcher& dispatcher)
      : output_(), server_(dispatcher, input_, output_) {}

  json call(const std::string& method,
            const json& params = json::object()) {
    const int id = ++next_id_;
    json request = {{"jsonrpc", "2.0"},
                    {"id", id},
                    {"method", method},
                    {"params", params}};
    return exchange(request.dump(), id);
  }

  json exchange(const std::string& line, int id) {
    last_messages_.clear();
    server_.process_line(line);
    last_messages_ = drain();
    for (const auto& message : last_messages_) {
      if (message.contains("id") && !message.at("id").is_null() &&
          message.at("id") == id) {
        return message;
      }
    }
    return json();
  }

  json raw(const std::string& line) {
    last_messages_.clear();
    server_.process_line(line);
    last_messages_ = drain();
    return last_messages_.empty() ? json() : last_messages_.front();
  }

  const std::vector<json>& last_messages() const { return last_messages_; }

  std::vector<json> events() const {
    std::vector<json> result;
    for (const auto& message : last_messages_) {
      if (message.value("method", std::string()) == "event") {
        result.push_back(message.at("params"));
      }
    }
    return result;
  }

 private:
  std::vector<json> drain() {
    std::vector<json> messages;
    const std::string text = output_.str();
    output_.str("");
    output_.clear();
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
      if (line.empty()) {
        continue;
      }
      json parsed = json::parse(line, nullptr, false);
      if (!parsed.is_discarded()) {
        messages.push_back(std::move(parsed));
      }
    }
    return messages;
  }

  std::istringstream input_;
  std::ostringstream output_;
  rpc::RpcLineServer server_;
  int next_id_ = 0;
  std::vector<json> last_messages_;
};

json result_of(const json& response) {
  if (!response.is_object() || response.contains("error")) {
    std::cerr << "unexpected response: " << response.dump() << "\n";
  }
  CHECK(response.is_object());
  CHECK(!response.contains("error"));
  if (!response.is_object() || response.contains("error")) {
    return json();
  }
  return response.value("result", json());
}

int error_code(const json& response) {
  if (!response.is_object() || !response.contains("error")) {
    return 0;
  }
  return response.at("error").value("code", 0);
}

bool has_event(const std::vector<json>& events, const std::string& type) {
  return std::any_of(events.begin(), events.end(), [&](const json& event) {
    return event.value("type", std::string()) == type;
  });
}

json first_event(const std::vector<json>& events, const std::string& type) {
  for (const auto& event : events) {
    if (event.value("type", std::string()) == type) {
      return event;
    }
  }
  return json();
}

class FakeAgentService final : public rpc::IAgentService {
 public:
  std::string last_steer;
  std::string last_follow_up;
  int cancelled_follow_up_id = 0;
  bool cancel_called = false;
  bool running = false;

  json prompt(const rpc::AgentPromptRequest& request,
              const rpc::RpcEventSink& on_event,
              std::string* error) override {
    (void)error;
    if (on_event) {
      on_event("agent.text_delta", {{"text", "Hel"}});
      on_event("agent.text_delta", {{"text", "lo"}});
      on_event("agent.usage",
               {{"usage", {{"inputTokens", 4}, {"outputTokens", 2}}}});
      on_event("agent.done", {{"status", "completed"}, {"text", "Hello"}});
    }
    return {{"runId", request.run_id.empty() ? "run-fake" : request.run_id},
            {"sessionId", request.session_id},
            {"status", "completed"},
            {"text", "Hello"}};
  }

  bool steer(const std::string& session_id, const std::string& text,
             std::string* error) override {
    (void)session_id;
    (void)error;
    last_steer = text;
    return true;
  }
  bool follow_up(const std::string& session_id, const std::string& text,
                 std::string* error, int* follow_up_id) override {
    (void)session_id;
    (void)error;
    last_follow_up = text;
    if (follow_up_id != nullptr) {
      *follow_up_id = 42;
    }
    return true;
  }
  bool cancel_follow_up(const std::string& session_id, int follow_up_id,
                        std::string* error) override {
    (void)session_id;
    (void)error;
    cancelled_follow_up_id = follow_up_id;
    return true;
  }
  bool cancel(const std::string& session_id, std::string* error) override {
    (void)session_id;
    (void)error;
    cancel_called = true;
    return true;
  }
  json status() const override {
    return {{"running", running}, {"sessionId", ""}, {"runId", ""}};
  }
};

class FakeEventSource final : public kantoku::supervisor::IEventSource {
 public:
  std::deque<kantoku::supervisor::SupervisorEvent> events;

  std::optional<kantoku::supervisor::SupervisorEvent> wait_for_event(
      int timeout_ms) override {
    (void)timeout_ms;
    if (events.empty()) {
      return std::nullopt;
    }
    const auto event = events.front();
    events.pop_front();
    return event;
  }
  bool has_pending_events() const override { return !events.empty(); }
};

class MockProvider final : public llm::ILlmProvider {
 public:
  int calls = 0;
  llm::LlmRequest last_request;
  std::vector<llm::LlmRequest> requests;
  std::vector<llm::ToolCall> tool_calls;
  // When set, requests whose system prompt is the topic-shift classifier get
  // this text instead of the normal reply.
  std::string classify_response;

  llm::ProviderKind kind() const override { return llm::ProviderKind::OpenAi; }

  llm::StreamResult stream(const llm::LlmRequest& request,
                           const llm::EventCallback& on_event,
                           const llm::AbortPredicate& is_cancelled) override {
    (void)is_cancelled;
    ++calls;
    last_request = request;
    requests.push_back(request);
    if (on_event) {
      const bool classifier =
          !classify_response.empty() &&
          request.system.find("topic-shift classifier") != std::string::npos;
      on_event(llm::LlmEvent::make_text(
          classifier ? classify_response : "Hello from mock"));
      // Tool calls are only emitted on the first turn so the loop can finish.
      if (calls == 1) {
        for (const auto& call : tool_calls) {
          on_event(llm::LlmEvent::make_tool_call(call));
        }
      }
      llm::Usage usage;
      usage.input_tokens = 3;
      usage.output_tokens = 2;
      on_event(llm::LlmEvent::make_usage(usage));
      on_event(llm::LlmEvent::make_done());
    }
    llm::StreamResult result;
    result.status = llm::StreamStatus::Completed;
    return result;
  }
};

void test_envelope_and_errors(rpc::RpcDispatcher& dispatcher, RpcClient& client) {
  const json ping = result_of(client.call("rpc.ping"));
  CHECK(ping.value("pong", false));

  const json version = result_of(client.call("rpc.version"));
  CHECK(version.value("protocolVersion", std::string()) ==
        std::string(rpc::kProtocolVersion));
  CHECK(!version.value("version", std::string()).empty());
  CHECK(version.at("methods").is_array());

  const json unknown = client.call("does.not.exist");
  CHECK(error_code(unknown) == -32601);

  const json invalid = client.call("session.get", json::object());
  CHECK(error_code(invalid) == -32602);

  const json parse_error = client.raw("{this is not json");
  CHECK(error_code(parse_error) == -32700);

  const json bad_request = client.raw(R"({"jsonrpc":"2.0","id":9})");
  CHECK(error_code(bad_request) == -32600);

  // Notifications never produce a response.
  client.raw(R"({"jsonrpc":"2.0","method":"rpc.ping","params":{}})");
  CHECK(client.last_messages().empty());
}

void test_workspace_and_projects(rpc::RpcDispatcher& dispatcher,
                                 RpcClient& client,
                                 const Workspace& workspace) {
  const json status = result_of(client.call("workspace.status"));
  CHECK(status.value("dataDir", std::string()) ==
        kantoku::platform::path_to_utf8(workspace.data_dir));
  CHECK(status.value("protocolVersion", std::string()) ==
        std::string(rpc::kProtocolVersion));

  const json created = result_of(
      client.call("project.create", {{"title", "Auth"}, {"goal", "ship"}}));
  const std::string project_id = created.value("id", std::string());
  CHECK(project_id.rfind("P-", 0) == 0);

  const json listed = result_of(client.call("project.list"));
  CHECK(listed.at("projects").size() == 1);

  const json fetched =
      result_of(client.call("project.get", {{"projectId", project_id}}));
  CHECK(fetched.value("title", std::string()) == "Auth");

  const json updated = result_of(
      client.call("project.update", {{"projectId", project_id},
                                     {"goal", "ship it"},
                                     {"status", "running"}}));
  CHECK(updated.value("goal", std::string()) == "ship it");

  const json pinned =
      result_of(client.call("project.pin", {{"projectId", project_id}}));
  CHECK(pinned.value("pinned", false));

  const json graph = result_of(client.call("workspace.graph"));
  CHECK(graph.at("nodes").is_array());
}

void test_sessions(rpc::RpcDispatcher& dispatcher, RpcClient& client) {
  const json created = result_of(
      client.call("session.create", {{"purpose", "rpc session"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());
  CHECK(has_event(client.events(), "session.created"));

  // session.create becomes the default session.
  CHECK(dispatcher.default_session_id() == session_id);

  const json listed = result_of(client.call("session.list"));
  CHECK(listed.value("count", 0) >= 1);

  const json fetched = result_of(client.call("session.get"));
  CHECK(fetched.at("session").value("id", std::string()) == session_id);
  CHECK(fetched.at("usage").value("inputTokens", -1) == 0);

  const json sent = result_of(
      client.call("session.send", {{"message", "please investigate"}}));
  CHECK(sent.value("ok", false));
  CHECK(has_event(client.events(), "session.input"));

  const json input = result_of(client.call(
      "session.read", {{"types", json::array({"session_input"})}}));
  CHECK(input.value("matched", 0) >= 1);
  CHECK(input.at("entries").back().value("content", std::string()).find(
            "please investigate") != std::string::npos);

  const json published = result_of(client.call(
      "session.publish",
      {{"output", {{"summary", "finished the rpc work"},
                   {"decisions", json::array({{{"key", "k1"},
                                               {"rationale", "small scope"},
                                               {"summary", "kept it simple"}}})}}}}));
  CHECK(published.value("ok", false));
  CHECK(has_event(client.events(), "session.output"));

  const json output = result_of(client.call("session.output"));
  CHECK(output.value("found", false));
  CHECK(output.at("output").value("summary", std::string()) ==
        "finished the rpc work");

  const json ports = result_of(client.call("port.list"));
  CHECK(ports.at("outValues").contains("summary"));
  CHECK(ports.at("outValues").at("summary").value("version", 0) >= 1);

  const json pinned =
      result_of(client.call("session.pin", {{"pinned", true}}));
  CHECK(pinned.value("pinned", false));

  // session.rename updates the header and the graph title that the UI shows.
  const json renamed = result_of(
      client.call("session.rename", {{"title", "RPC RENAMED"}}));
  CHECK(renamed.value("ok", false));
  CHECK(renamed.at("data").value("title", std::string()) == "RPC RENAMED");
  CHECK(has_event(client.events(), "session.renamed"));
  const json after_rename = result_of(client.call("session.get"));
  CHECK(after_rename.at("session").value("title", std::string()) ==
        "RPC RENAMED");
  bool saw_renamed_purpose = false;
  const json after_rename_list = result_of(client.call("session.list"));
  for (const auto& item : after_rename_list.at("sessions")) {
    if (item.value("sessionId", std::string()) == session_id) {
      saw_renamed_purpose =
          item.value("purpose", std::string()) == "RPC RENAMED";
    }
  }
  CHECK(saw_renamed_purpose);
  const json blank_rename = client.call("session.rename", {{"title", "  "}});
  CHECK(blank_rename.contains("error"));

  const json status =
      result_of(client.call("session.status", {{"status", "idle"}}));
  CHECK(status.value("status", std::string()) == "idle");
  CHECK(result_of(client.call("session.status", {{"status", "active"}}))
            .value("status", std::string()) == "active");

  // session.layout persists layoutX/layoutY into graph.json and emits an event.
  const json laid_out = result_of(client.call(
      "session.layout",
      {{"sessionId", session_id}, {"layoutX", 320.0}, {"layoutY", 180.0}}));
  CHECK(laid_out.value("ok", false));
  CHECK(laid_out.value("layoutX", -1.0) == 320.0);
  CHECK(laid_out.value("layoutY", -1.0) == 180.0);
  CHECK(has_event(client.events(), "session.layout"));

  const json graph_with_layout = result_of(client.call("workspace.graph"));
  bool saw_layout = false;
  for (const auto& node : graph_with_layout.at("nodes")) {
    if (node.value("sessionId", std::string()) == session_id) {
      CHECK(node.value("layoutX", -1.0) == 320.0);
      CHECK(node.value("layoutY", -1.0) == 180.0);
      saw_layout = true;
    }
  }
  CHECK(saw_layout);

  // Reloading from a copied data_dir preserves layoutX/layoutY.
  const fs::path copy_dir = dispatcher.data_dir().parent_path() / "data-copy";
  fs::create_directories(copy_dir);
  fs::copy_file(dispatcher.data_dir() / "graph.json", copy_dir / "graph.json",
                fs::copy_options::overwrite_existing);
  rpc::RpcDispatcherOptions copy_opts;
  copy_opts.workspace = dispatcher.workspace();
  copy_opts.data_dir = copy_dir;
  rpc::RpcDispatcher copy_dispatcher(copy_opts);
  RpcClient copy_client(copy_dispatcher);
  const json copied_graph = result_of(copy_client.call("workspace.graph"));
  bool saw_copied_layout = false;
  for (const auto& node : copied_graph.at("nodes")) {
    if (node.value("sessionId", std::string()) == session_id) {
      CHECK(node.value("layoutX", -1.0) == 320.0);
      CHECK(node.value("layoutY", -1.0) == 180.0);
      saw_copied_layout = true;
    }
  }
  CHECK(saw_copied_layout);

  // Invalid layout params return InvalidParams; reset clears all positions.
  const json bad_layout =
      client.call("session.layout", {{"sessionId", session_id}, {"layoutX", 10}});
  CHECK(error_code(bad_layout) == -32602);
  const json reset_layout =
      result_of(client.call("session.layout", {{"reset", true}}));
  CHECK(reset_layout.value("reset", false));
  const json graph_after_reset = result_of(client.call("workspace.graph"));
  for (const auto& node : graph_after_reset.at("nodes")) {
    if (node.value("sessionId", std::string()) == session_id) {
      CHECK(!node.contains("layoutX"));
      CHECK(!node.contains("layoutY"));
    }
  }

  // Child session connected through a port receives the parent output.
  const json child = result_of(
      client.call("session.create", {{"purpose", "child session"}}));
  const std::string child_id = child.value("sessionId", std::string());
  CHECK(!child_id.empty());
  result_of(client.call("session.connect", {{"fromSession", session_id},
                                            {"toSession", child_id},
                                            {"fromPort", "summary"},
                                            {"toPort", "instructions"}}));
  result_of(client.call("session.publish",
                        {{"sessionId", session_id},
                         {"output", {{"summary", "second version"}}}}));
  const json child_input = result_of(client.call(
      "session.read",
      {{"sessionId", child_id},
       {"types", json::array({"session_input"})}}));
  CHECK(child_input.value("matched", 0) >= 1);

  // Archiving requires approval, then succeeds with approved=true.
  const json denied = client.call("session.archive", {{"sessionId", child_id}});
  CHECK(error_code(denied) == -32004);
  CHECK(denied.at("error").at("data").value("needsConfirmation", false));
  const json archived = result_of(client.call(
      "session.archive", {{"sessionId", child_id}, {"approved", true}}));
  CHECK(archived.value("ok", false));
  CHECK(archived.at("data").value("status", std::string()) == "archived");

  // The `session` tool's publish subcommand goes through the dispatcher's
  // thread-safe session_action wrapper and reports refresh_session.
  kantoku::tools::SessionToolDeps deps;
  deps.handle = [&dispatcher](const std::string& action,
                              const nlohmann::json& params) {
    return dispatcher.session_action(action, params);
  };
  kantoku::tools::ToolRegistry registry;
  kantoku::tools::register_session_tools(registry, std::move(deps));
  kantoku::tools::ToolContext context;
  context.session_id = session_id;
  const auto tool_published = registry.invoke(
      "session", {{"action", "publish"}, {"summary", "TOOL-SUMMARY"}},
      context);
  CHECK(tool_published.ok);
  CHECK(tool_published.refresh_session);
  const json tool_output = result_of(
      client.call("session.output", {{"sessionId", session_id}}));
  CHECK(tool_output.at("output").value("summary", std::string()) ==
        "TOOL-SUMMARY");

  const auto unknown =
      registry.invoke("session", {{"action", "nope"}}, context);
  CHECK(!unknown.ok);
  CHECK(unknown.error.find("unknown session action") != std::string::npos);
  const json error_envelope = dispatcher.session_action(
      "publish_output", {{"output", nlohmann::json::object()}});
  CHECK(!error_envelope.value("ok", true));
  CHECK(error_envelope.contains("error"));
}

void test_session_io_regression(rpc::RpcDispatcher& dispatcher,
                                RpcClient& client) {
  const json producer = result_of(client.call(
      "session.create", {{"purpose", "io producer"}}));
  const json consumer = result_of(client.call(
      "session.create", {{"purpose", "io consumer"}}));
  const std::string producer_id = producer.value("sessionId", std::string());
  const std::string consumer_id = consumer.value("sessionId", std::string());
  CHECK(!producer_id.empty());
  CHECK(!consumer_id.empty());

  // --- input: session.send -> session.read(session_input) + port.list -----
  const json sent = result_of(client.call(
      "session.send",
      {{"sessionId", consumer_id},
       {"message", "IO-INPUT-MESSAGE"},
       {"attachments", json::array({"doc/io-input.md"})}}));
  CHECK(sent.value("ok", false));

  const json input_read = result_of(client.call(
      "session.read",
      {{"sessionId", consumer_id},
       {"types", json::array({"session_input"})}}));
  bool saw_input = false;
  for (const auto& entry : input_read.at("entries")) {
    const std::string content = entry.value("content", std::string());
    if (content.find("IO-INPUT-MESSAGE") != std::string::npos) {
      CHECK_EQ(entry.value("port", std::string()),
               std::string("in.instructions"));
      CHECK(entry.contains("attachments"));
      CHECK_EQ(entry.at("attachments").at(0).get<std::string>(),
               std::string("doc/io-input.md"));
      CHECK(content.find("[Attached files]") != std::string::npos);
      saw_input = true;
    }
  }
  CHECK(saw_input);

  const json consumer_ports =
      result_of(client.call("port.list", {{"sessionId", consumer_id}}));
  CHECK(consumer_ports.at("inValues").contains("instructions"));
  const json& instructions = consumer_ports.at("inValues").at("instructions");
  CHECK(instructions.is_array());
  CHECK(!instructions.empty());
  CHECK_EQ(instructions.back().value("value", std::string()),
           std::string("IO-INPUT-MESSAGE"));

  // Connect before the first publish so the first delivery is a full value
  // and the second publish is a diff.
  result_of(client.call("session.connect",
                        {{"fromSession", producer_id},
                         {"toSession", consumer_id},
                         {"fromPort", "summary"},
                         {"toPort", "instructions"}}));

  // --- output: publish -> session.output + port.list(outValues) -----------
  const json first_publish = result_of(client.call(
      "session.publish",
      {{"sessionId", producer_id},
       {"output",
        {{"summary", "IO-OUTPUT-1"},
         {"decisions",
          json::array({{{"key", "io"},
                        {"rationale", "first decision"}}})},
         {"openIssues", "none"},
         {"attachments", json::array({"doc/io-output.md"})}}}}));
  CHECK(first_publish.value("ok", false));
  CHECK_EQ(first_publish.at("data").value("version", 0), 1);

  const json first_output = result_of(
      client.call("session.output", {{"sessionId", producer_id}}));
  CHECK(first_output.value("found", false));
  CHECK_EQ(first_output.value("version", 0), 1);
  CHECK_EQ(first_output.at("output").value("summary", std::string()),
           std::string("IO-OUTPUT-1"));

  const json producer_ports =
      result_of(client.call("port.list", {{"sessionId", producer_id}}));
  CHECK(producer_ports.at("outValues").contains("summary"));
  CHECK_EQ(producer_ports.at("outValues").at("summary").value("version", 0), 1);
  CHECK_EQ(producer_ports.at("outValues").at("summary").at("value").get<std::string>(),
           std::string("IO-OUTPUT-1"));

  // --- output -> input delivery: second publish is a diff ----------------
  const json second_publish = result_of(client.call(
      "session.publish",
      {{"sessionId", producer_id},
       {"output",
        {{"summary", "IO-OUTPUT-2"},
         {"attachments", json::array({"doc/io-output-2.md"})}}}}));
  CHECK(second_publish.value("ok", false));
  CHECK_EQ(second_publish.at("data").value("version", 0), 2);

  const json delivered = result_of(client.call(
      "session.read",
      {{"sessionId", consumer_id},
       {"types", json::array({"session_input"})}}));
  bool saw_delivery = false;
  for (const auto& entry : delivered.at("entries")) {
    const std::string content = entry.value("content", std::string());
    if (content.find("IO-OUTPUT-2") == std::string::npos) {
      continue;
    }
    CHECK_EQ(entry.value("fromSession", std::string()), producer_id);
    CHECK_EQ(entry.value("port", std::string()), std::string("in.instructions"));
    CHECK_EQ(entry.value("version", 0), 2);
    CHECK(entry.value("diff", false));
    CHECK(entry.contains("attachments"));
    CHECK_EQ(entry.at("attachments").at(0).get<std::string>(),
             std::string("doc/io-output-2.md"));
    saw_delivery = true;
  }
  CHECK(saw_delivery);

  const json consumer_ports_after =
      result_of(client.call("port.list", {{"sessionId", consumer_id}}));
  const json& instructions_after =
      consumer_ports_after.at("inValues").at("instructions");
  bool saw_delivered_value = false;
  for (const auto& item : instructions_after) {
    if (item.value("fromSession", std::string()) == producer_id &&
        item.value("version", 0) == 2) {
      saw_delivered_value = true;
    }
  }
  CHECK(saw_delivered_value);
  CHECK(!instructions_after.empty());
  CHECK(instructions_after.back().contains("attachments"));
  CHECK_EQ(instructions_after.back().at("attachments").at(0).get<std::string>(),
           std::string("doc/io-output-2.md"));

  const json second_output = result_of(
      client.call("session.output", {{"sessionId", producer_id}}));
  CHECK_EQ(second_output.value("version", 0), 2);
  CHECK_EQ(second_output.at("output").value("summary", std::string()),
           std::string("IO-OUTPUT-2"));

  // A missing session must fail both input and output reads.
  const json missing_input = client.call(
      "session.read",
      {{"sessionId", "sess_missing"}, {"types", json::array({"session_input"})}});
  CHECK(error_code(missing_input) == -32001);
  const json missing_output =
      client.call("session.output", {{"sessionId", "sess_missing"}});
  CHECK(error_code(missing_output) == -32001);
}

void test_session_read_all_entries() {
  Workspace ws = make_workspace("session-read-all");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  kantoku::session::Session session =
      kantoku::session::Session::create_in(ws.data_dir, "Long session", "");
  const std::string session_id = session.header().id;
  for (int i = 0; i < 250; ++i) {
    session.append_message("user", "entry-" + std::to_string(i));
  }

  const json bounded = result_of(client.call(
      "session.read", {{"sessionId", session_id}, {"limit", 1000}}));
  CHECK(bounded.value("matched", 0) >= 250);
  CHECK_EQ(bounded.at("entries").size(), std::size_t{200});

  const json all = result_of(client.call(
      "session.read", {{"sessionId", session_id}, {"limit", 0}}));
  CHECK(all.value("matched", 0) >= 250);
  CHECK_EQ(all.at("entries").size(), all.at("matched").get<std::size_t>());
}

// The paged session.read answers leaves and branch points from SQLite rows
// without parsing the session. It must match the full read (limit 0), which
// goes through the parsed Session.
void test_session_read_summary_matches_full() {
  Workspace ws = make_workspace("session-read-summary");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  kantoku::session::Session session =
      kantoku::session::Session::create_in(ws.data_dir, "Branchy session", "");
  const std::string session_id = session.header().id;
  const std::string root = session.append_message("user", "root question");
  const std::string a1 = session.append_message("assistant", "first answer");
  session.append_label(a1, "keep this");
  const std::string a2 = session.append_message("user", "follow-up on first");
  session.branch(root);
  session.append_message("assistant", "alternative answer");
  session.append_message("user", "alternative follow-up");
  session.branch(a2);
  session.append_message("assistant", "last answer on the first branch");
  CHECK(session.save());

  const json fast = result_of(client.call(
      "session.read", {{"sessionId", session_id}, {"limit", 3}}));
  const json full = result_of(client.call(
      "session.read", {{"sessionId", session_id}, {"limit", 0}}));
  CHECK_EQ(fast.at("entries").size(), std::size_t{3});
  CHECK_EQ(fast.value("total", std::size_t{0}), std::size_t{7});
  CHECK(!fast.at("leaves").empty());
  CHECK(fast.at("leaves") == full.at("leaves"));
  CHECK(fast.at("branchPoints") == full.at("branchPoints"));
  CHECK(fast.value("activeLeaf", std::string()) ==
        full.value("activeLeaf", std::string()));
  CHECK_EQ(fast.value("leafCount", 0), full.value("leafCount", 0));
}

// session.get is answered from SQLite without parsing the session. Its usage
// totals, tree and header must match the parsed Session of the same file,
// including usage carried by message fields and by usage entries.
void test_session_get_matches_parsed_session() {
  Workspace ws = make_workspace("session-get-summary");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  kantoku::session::Session session =
      kantoku::session::Session::create_in(ws.data_dir, "Usage session", "");
  const std::string session_id = session.header().id;
  const std::string root = session.append_message("user", "question");
  session.append_message("assistant", "answer", "",
                         json{{"input", 10}, {"output", 4}, {"cost", 0.5}});
  session.append_usage(json{{"input_tokens", 7}, {"output_tokens", 2}},
                       "assistant");
  session.append_message("assistant", "no usage here");
  session.append_message("assistant", "string usage", "",
                         json("not an object"));
  session.branch(root);
  session.append_message("assistant", "other branch", "",
                         json{{"prompt_tokens", 3}});
  session.append_harness_change("review", "coding");
  CHECK(session.save());

  const json fetched =
      result_of(client.call("session.get", {{"sessionId", session_id}}));
  const auto loaded = kantoku::session::Session::load(session.path());
  CHECK(loaded.has_value());
  CHECK(fetched.at("usage") ==
        kantoku::rpc::usage_totals_to_json(loaded->aggregate_usage()));
  CHECK_EQ(fetched.value("entryCount", std::size_t{0}),
           loaded->entries().size());
  CHECK(fetched.value("activeLeaf", std::string()) == loaded->active_leaf());
  CHECK_EQ(fetched.value("leafCount", std::size_t{0}), loaded->leaves().size());
  CHECK(fetched.at("session") == loaded->header().to_json());
  const json full = result_of(client.call(
      "session.read", {{"sessionId", session_id}, {"limit", 0}}));
  CHECK(fetched.at("leaves") == full.at("leaves"));
  CHECK(fetched.at("branchPoints") == full.at("branchPoints"));

  // session.harness.get for the active leaf and for a branch without a change
  // must match the parsed session's rules.
  const json harness_active =
      result_of(client.call("session.harness.get", {{"sessionId", session_id}}));
  CHECK(harness_active.value("harness", std::string()) ==
        kantoku::session::effective_harness(*loaded, ""));
  const json harness_root = result_of(client.call(
      "session.harness.get", {{"sessionId", session_id}, {"leaf", root}}));
  CHECK(harness_root.value("harness", std::string()) ==
        kantoku::session::effective_harness(*loaded, root));
  CHECK(harness_root.value("source", std::string()) == "header" ||
        harness_root.value("source", std::string()) == "default");

  // usage.get for one session, and for all sessions, reads SQLite too.
  const json usage_one =
      result_of(client.call("usage.get", {{"sessionId", session_id}}));
  CHECK(usage_one.at("totals") ==
        kantoku::rpc::usage_totals_to_json(loaded->aggregate_usage()));
  const json usage_all = result_of(client.call("usage.get"));
  CHECK(usage_all.value("sessions", 0) >= 1);
  CHECK(usage_all.at("totals") != json());
}

void test_session_branch_and_fork_rpc() {
  Workspace ws = make_workspace("session-branch-fork");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  const json created = result_of(
      client.call("session.create", {{"purpose", "branch rpc root"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());
  const json fetched =
      result_of(client.call("session.get", {{"sessionId", session_id}}));
  const std::string session_path = fetched.value("path", std::string());
  CHECK(!session_path.empty());

  // Append on disk through a separate Session copy (like an agent run does),
  // leaving SessionManager's cached copy stale.
  std::string m1;
  std::string m2;
  std::string m3;
  {
    auto external =
        kantoku::session::Session::load(fs::path(session_path), nullptr);
    CHECK(external.has_value());
    if (external.has_value()) {
      m1 = external->append_message("user", "branch-rpc-m1");
      m2 = external->append_message("assistant", "branch-rpc-m2");
      m3 = external->append_message("user", "branch-rpc-m3");
      CHECK(external->save());
    }
  }

  // Branching to the newest on-disk entry succeeds and preserves entries.
  const json branched = result_of(client.call(
      "session.branch", {{"sessionId", session_id}, {"entryId", m3}}));
  CHECK(branched.value("ok", false));
  CHECK(branched.at("data").value("activeLeaf", std::string()) == m3);
  CHECK(branched.at("data").value("leafCount", 0) >= 1);
  CHECK(branched.at("data").value("branchEntries", 0) >= 4);
  {
    const auto on_disk =
        kantoku::session::Session::load(fs::path(session_path), nullptr);
    CHECK(on_disk.has_value());
    if (on_disk.has_value()) {
      CHECK_EQ(on_disk->active_leaf(), m3);
      CHECK(on_disk->find(m1) != nullptr);
      CHECK(on_disk->find(m2) != nullptr);
      CHECK(on_disk->find(m3) != nullptr);
    }
  }

  // Branch to m1 and append m4 on a separate copy: active path is c0 -> m1 ->
  // m4 and m1 becomes a branch point between m2 and m4.
  result_of(client.call(
      "session.branch", {{"sessionId", session_id}, {"entryId", m1}}));
  std::string m4;
  {
    auto external =
        kantoku::session::Session::load(fs::path(session_path), nullptr);
    CHECK(external.has_value());
    if (external.has_value()) {
      CHECK_EQ(external->active_leaf(), m1);
      m4 = external->append_message("assistant", "branch-rpc-m4");
      CHECK(external->save());
    }
  }

  const json read = result_of(client.call(
      "session.read",
      {{"sessionId", session_id}, {"branchOnly", true}, {"limit", 0}}));
  CHECK(read.value("activeLeaf", std::string()) == m4);
  std::vector<std::string> read_ids;
  for (const auto& entry : read.at("entries")) {
    read_ids.push_back(entry.value("id", std::string()));
  }
  CHECK(std::find(read_ids.begin(), read_ids.end(), m1) != read_ids.end());
  CHECK(std::find(read_ids.begin(), read_ids.end(), m4) != read_ids.end());
  CHECK(std::find(read_ids.begin(), read_ids.end(), m2) == read_ids.end());
  CHECK(std::find(read_ids.begin(), read_ids.end(), m3) == read_ids.end());
  CHECK_EQ(read.at("matched").get<std::size_t>(), read_ids.size());

  const json& leaves = read.at("leaves");
  CHECK_EQ(leaves.size(), std::size_t{2});
  bool saw_active = false;
  bool saw_inactive = false;
  for (const auto& leaf : leaves) {
    const std::string leaf_id = leaf.value("entryId", std::string());
    if (leaf_id == m4) {
      CHECK(leaf.value("isActive", false));
      saw_active = true;
    } else if (leaf_id == m3) {
      CHECK(!leaf.value("isActive", true));
      saw_inactive = true;
    }
    CHECK(leaf.contains("parentId"));
    CHECK(leaf.contains("ts"));
    CHECK(leaf.contains("role"));
    CHECK(leaf.contains("preview"));
    CHECK(leaf.contains("label"));
    CHECK(leaf.value("messageCount", 0) >= 1);
  }
  CHECK(saw_active);
  CHECK(saw_inactive);

  const json& branch_points = read.at("branchPoints");
  CHECK(branch_points.contains(m1));
  const json& point = branch_points.at(m1);
  CHECK_EQ(point.at("children").size(), std::size_t{2});
  CHECK(point.at("children").at(0).get<std::string>() == m2);
  CHECK(point.at("children").at(1).get<std::string>() == m4);
  CHECK_EQ(point.at("activeChildIndex").get<int>(), 1);

  // session.tree exposes the same branch structure.
  const json tree = result_of(
      client.call("session.tree", {{"sessionId", session_id}}));
  CHECK(tree.value("activeLeaf", std::string()) == m4);
  CHECK_EQ(tree.at("leaves").size(), std::size_t{2});
  CHECK(tree.at("branchPoints").contains(m1));

  // Fork at m2 clones only the history up to m2 (not m3/m4).
  const json forked = result_of(client.call(
      "session.fork",
      {{"sessionId", session_id},
       {"entryId", m2},
       {"purpose", "RPC-FORK-AT-M2"}}));
  CHECK(forked.value("ok", false));
  const std::string fork_id = forked.value("sessionId", std::string());
  CHECK(!fork_id.empty());
  const json fork_read = result_of(client.call(
      "session.read", {{"sessionId", fork_id}, {"limit", 0}}));
  std::vector<std::string> fork_ids;
  for (const auto& entry : fork_read.at("entries")) {
    fork_ids.push_back(entry.value("id", std::string()));
  }
  CHECK(std::find(fork_ids.begin(), fork_ids.end(), m1) != fork_ids.end());
  CHECK(std::find(fork_ids.begin(), fork_ids.end(), m2) != fork_ids.end());
  CHECK(std::find(fork_ids.begin(), fork_ids.end(), m3) == fork_ids.end());
  CHECK(std::find(fork_ids.begin(), fork_ids.end(), m4) == fork_ids.end());
  const json fork_get =
      result_of(client.call("session.get", {{"sessionId", fork_id}}));
  CHECK(fork_get.at("session").value("title", std::string()) ==
        "RPC-FORK-AT-M2");

  const json bad_fork = client.call(
      "session.fork",
      {{"sessionId", session_id}, {"entryId", "missing-rpc-entry"}});
  CHECK(error_code(bad_fork) == -32001);

  // An active foreground agent run blocks branch switching with Conflict.
  FakeAgentService fake;
  fake.running = true;
  dispatcher.set_agent_service(&fake);
  const json conflict = client.call(
      "session.branch", {{"sessionId", session_id}, {"entryId", m1}});
  CHECK(error_code(conflict) == -32002);
  CHECK(conflict.at("error").value("message", std::string()).find(
            "cannot switch branch while an agent run is active in this "
            "session") != std::string::npos);
  fake.running = false;
  dispatcher.set_agent_service(nullptr);
  const json unblocked = result_of(client.call(
      "session.branch", {{"sessionId", session_id}, {"entryId", m1}}));
  CHECK(unblocked.value("ok", false));
  CHECK(unblocked.at("data").value("activeLeaf", std::string()) == m1);
}

void test_tasks(rpc::RpcDispatcher& dispatcher, RpcClient& client) {
  const json first =
      result_of(client.call("task.create", {{"title", "first task"}}));
  const std::string first_id = first.value("id", std::string());
  CHECK(first_id.rfind("T-", 0) == 0);
  CHECK(has_event(client.events(), "task.created"));

  const json second = result_of(client.call(
      "task.create", {{"title", "second task"}, {"priority", 5}}));
  const std::string second_id = second.value("id", std::string());
  CHECK(second_id != first_id);

  const json fetched =
      result_of(client.call("task.get", {{"taskId", first_id}}));
  CHECK(fetched.value("title", std::string()) == "first task");

  const json listed = result_of(client.call("task.list"));
  CHECK(listed.at("tasks").size() == 2);
  CHECK(listed.at("summary").value("open", 0) == 2);

  const json queued = result_of(
      client.call("task.status", {{"taskId", first_id}, {"status", "queued"}}));
  CHECK(queued.value("status", std::string()) == "queued");
  CHECK(has_event(client.events(), "task.status"));

  const json dependency = result_of(
      client.call("task.depends.add",
                  {{"taskId", second_id}, {"dependencyId", first_id}}));
  CHECK(dependency.value("action", std::string()) == "add");
  CHECK(result_of(client.call("task.get", {{"taskId", second_id}}))
            .at("dependsOn")
            .size() == 1);

  const json updated = result_of(
      client.call("task.update", {{"taskId", second_id},
                                  {"title", "renamed"},
                                  {"labels", json::array({"p2"})}}));
  CHECK(updated.value("title", std::string()) == "renamed");

  const json events = result_of(client.call("task.events", {{"limit", 10}}));
  CHECK(events.value("total", 0) > 0);

  const json imported = result_of(client.call(
      "task.import",
      {{"markdown",
        "## T-90 imported task\n\nbody line\n"}}));
  CHECK(imported.value("ok", false));
  CHECK(imported.at("importedIds").size() == 1);

  const json deleted =
      result_of(client.call("task.delete", {{"taskId", "T-90"}}));
  CHECK(deleted.value("deleted", false));
}

void test_escalation_and_triage(RpcClient& client,
                                const std::string& task_id) {
  const json escalation = result_of(client.call(
      "escalate.create",
      {{"taskId", task_id},
       {"question", "retry or stop?"},
       {"guidance", "the build failed twice"},
       {"expect", json::array({"retry", "stop"})}}));
  const std::string escalation_id =
      escalation.value("id", std::string());
  CHECK(!escalation_id.empty());
  CHECK(has_event(client.events(), "escalation.created"));

  const json open =
      result_of(client.call("escalate.list", {{"openOnly", true}}));
  CHECK(open.at("escalations").size() == 1);

  const json answered = result_of(
      client.call("escalate.answer",
                  {{"escalationId", escalation_id},
                   {"answer", "retry"},
                   {"rationale", "a transient failure is likely"}}));
  CHECK(answered.value("answered", false));
  CHECK(has_event(client.events(), "escalation.answered"));

  const json remaining =
      result_of(client.call("escalate.list", {{"openOnly", true}}));
  CHECK(remaining.at("escalations").empty());

  // Answering twice is rejected.
  CHECK(error_code(client.call("escalate.answer",
                               {{"escalationId", escalation_id},
                                {"answer", "stop"},
                                {"rationale", "again"}})) != 0);

  const json triage = result_of(client.call(
      "triage.create", {{"taskId", task_id},
                        {"failureClass", "timeout"},
                        {"detail", "worker exceeded 10 minutes"}}));
  const std::string triage_id = triage.value("id", std::string());
  CHECK(!triage_id.empty());
  CHECK(triage.at("recommendations").size() > 0);

  const json resolved = result_of(
      client.call("triage.resolve",
                  {{"triageId", triage_id}, {"action", "retry"}}));
  CHECK(resolved.value("ok", false));
  CHECK(has_event(client.events(), "triage.resolved"));
}

void test_agent_and_usage(rpc::RpcDispatcher& dispatcher, RpcClient& client,
                         const Workspace& workspace) {
  FakeAgentService fake;
  dispatcher.set_agent_service(&fake);

  const json prompted = result_of(
      client.call("agent.prompt", {{"prompt", "hello agent"}}));
  CHECK(prompted.value("text", std::string()) == "Hello");
  const auto events = client.events();
  CHECK(has_event(events, "agent.text_delta"));
  CHECK(has_event(events, "agent.usage"));
  CHECK(has_event(events, "agent.done"));
  CHECK(events.size() == 4);
  // Event sequence numbers are monotonic.
  for (std::size_t i = 1; i < events.size(); ++i) {
    CHECK(events[i].value("seq", 0) > events[i - 1].value("seq", 0));
  }

  const json steer = result_of(
      client.call("agent.steer", {{"text", "focus on tests"}}));
  CHECK(steer.value("ok", false));
  CHECK(fake.last_steer == "focus on tests");

  const json follow = result_of(
      client.call("agent.follow_up", {{"text", "then summarize"}}));
  CHECK(follow.value("ok", false));
  CHECK(follow.value("followUpId", 0) == 42);
  CHECK(fake.last_follow_up == "then summarize");

  const json follow_cancelled = result_of(
      client.call("agent.follow_up_cancel", {{"followUpId", 42}}));
  CHECK(follow_cancelled.value("ok", false));
  CHECK(follow_cancelled.value("followUpId", 0) == 42);
  CHECK(fake.cancelled_follow_up_id == 42);

  const json cancelled = result_of(client.call("agent.cancel"));
  CHECK(cancelled.value("ok", false));
  CHECK(fake.cancel_called);

  const json status = result_of(client.call("agent.status"));
  CHECK(status.value("configured", false));

  // Real AgentLoop-backed service with a mock provider.
  MockProvider provider;
  rpc::SessionAgentServiceOptions options;
  options.data_dir = workspace.data_dir;
  options.workspace = workspace.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(workspace.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const json created = result_of(
      client.call("session.create", {{"purpose", "agent session"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());

  const json response =
      result_of(client.call("agent.prompt", {{"sessionId", session_id},
                                             {"prompt", "say hello"}}));
  CHECK(response.value("text", std::string()) == "Hello from mock");
  CHECK(response.value("status", std::string()) == "completed");
  const auto real_events = client.events();
  CHECK(has_event(real_events, "agent.text_delta"));
  CHECK(first_event(real_events, "agent.text_delta")
            .value("text", std::string()) == "Hello from mock");
  CHECK(has_event(real_events, "agent.usage"));
  CHECK(has_event(real_events, "agent.done"));

  const json usage =
      result_of(client.call("usage.get", {{"sessionId", session_id}}));
  CHECK(usage.at("totals").value("inputTokens", 0) == 3);
  CHECK(usage.at("totals").value("outputTokens", 0) == 2);

  const json history = result_of(client.call(
      "session.read",
      {{"sessionId", session_id}, {"types", json::array({"message"})}}));
  CHECK(history.value("matched", 0) >= 2);

  // The saved session is loadable from disk by id.
  CHECK(dispatcher.default_session_id() == session_id);
}

void test_harness_rpc(rpc::RpcDispatcher& dispatcher, RpcClient& client) {
  dispatcher.set_agent_service(nullptr);

  const json listed = result_of(client.call("harness.list"));
  CHECK(listed.at("harnesses").size() == 3);
  bool saw_design = false;
  for (const auto& item : listed.at("harnesses")) {
    if (item.value("id", std::string()) != "design") {
      continue;
    }
    saw_design = true;
    CHECK(item.value("driver", std::string()) == "agent");
    CHECK(item.at("permissions").value("write", std::string()) == "scoped");
    CHECK(item.at("permissions").value("exec", std::string()) == "full");
    bool allow_bash = false;
    for (const auto& tool : item.at("tools").at("allow")) {
      if (tool.is_string() && tool.get<std::string>() == "bash") {
        allow_bash = true;
      }
    }
    CHECK(allow_bash);
  }
  CHECK(saw_design);
  CHECK(listed.at("errors").is_array());

  const json created = result_of(client.call(
      "session.create",
      {{"purpose", "harness session"}, {"harness", "design"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());
  CHECK(created.at("data").value("harness", std::string()) == "design");

  const json initial = result_of(
      client.call("session.harness.get", {{"sessionId", session_id}}));
  CHECK(initial.value("harness", std::string()) == "design");
  CHECK(initial.value("source", std::string()) == "header");

  const json changed = result_of(client.call(
      "session.harness.set",
      {{"sessionId", session_id}, {"harness", "coding"}, {"reason", "user"}}));
  CHECK(changed.value("harness", std::string()) == "coding");
  CHECK(changed.value("previous", std::string()) == "design");
  CHECK(!changed.value("pending", true));
  CHECK(has_event(client.events(), "session.harness_changed"));

  const json after = result_of(
      client.call("session.harness.get", {{"sessionId", session_id}}));
  CHECK(after.value("harness", std::string()) == "coding");
  CHECK(after.value("source", std::string()) == "change");
  CHECK(!after.value("entryId", std::string()).empty());

  // An unknown harness is rejected and a missing session is not found.
  CHECK(error_code(client.call(
            "session.harness.set",
            {{"sessionId", session_id}, {"harness", "nope"}})) == -32602);
  CHECK(error_code(client.call(
            "session.harness.get", {{"sessionId", "sess_missing"}})) == -32001);
}

void test_harness_agent_runs(rpc::RpcDispatcher& dispatcher, RpcClient& client,
                            const Workspace& workspace) {
  std::error_code code;
  fs::create_directories(workspace.workspace / "src", code);
  fs::create_directories(workspace.workspace / "doc", code);

  std::vector<std::string> harness_errors;
  const kantoku::harness::HarnessRegistry registry =
      kantoku::harness::HarnessRegistry::load(
          {workspace.data_dir, workspace.workspace, true}, &harness_errors);
  CHECK(harness_errors.empty());

  auto write_called = std::make_shared<bool>(false);
  auto bash_called = std::make_shared<bool>(false);
  kantoku::tools::ToolRegistry tools;
  {
    kantoku::tools::ToolDefinition definition;
    definition.name = "read";
    definition.description = "read";
    tools.add(std::move(definition));
  }
  {
    kantoku::tools::ToolDefinition definition;
    definition.name = "write";
    definition.description = "write";
    definition.handler = [write_called](
                             const nlohmann::json&,
                             const kantoku::tools::ToolContext&) {
      *write_called = true;
      return kantoku::tools::ToolResult::success("written");
    };
    tools.add(std::move(definition));
  }
  {
    kantoku::tools::ToolDefinition definition;
    definition.name = "bash";
    definition.description = "bash";
    definition.handler = [bash_called](
                             const nlohmann::json&,
                             const kantoku::tools::ToolContext&) {
      *bash_called = true;
      return kantoku::tools::ToolResult::success("ran");
    };
    tools.add(std::move(definition));
  }

  MockProvider provider;
  provider.tool_calls.push_back(
      {"call-1", "write", R"({"path":"doc/secret.md","content":"x"})"});

  rpc::SessionAgentServiceOptions options;
  options.data_dir = workspace.data_dir;
  options.workspace = workspace.workspace;
  options.provider = std::shared_ptr<llm::ILlmProvider>(
      &provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(workspace.data_dir);
  options.config.provider.model = "mock-model";
  options.config.roles.default_model = "default-model";
  options.config.roles.design = "design-model";
  options.config.roles.supervisor = "supervisor-model";
  options.config.harness_switch.follow_model_role = true;
  options.tools = tools;
  options.harness_registry = registry;
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const json created =
      result_of(client.call("session.create", {{"purpose", "harness agent"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());

  bool approval_called = false;
  rpc::AgentPromptRequest request;
  request.session_id = session_id;
  request.prompt = "design the feature";
  request.harness = "design";
  request.allowed_read_dirs = {
      kantoku::platform::path_to_utf8(workspace.workspace)};
  request.allowed_write_dirs = {
      kantoku::platform::path_to_utf8(workspace.workspace / "src")};
  request.approve_outside_path = [&approval_called](
                                     const std::string&, const fs::path&,
                                     const std::string&) {
    approval_called = true;
    return true;
  };

  std::string error;
  const json response = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK(response.is_object());
  CHECK(response.value("status", std::string()) == "completed");

  const auto has_tool = [](const llm::LlmRequest& llm_request,
                           const std::string& name) {
    return std::any_of(llm_request.tools.begin(), llm_request.tools.end(),
                       [&name](const llm::LlmTool& tool) {
                         return tool.name == name;
                       });
  };
  // design: bash is available (full exec), but write/edit are removed because
  // the scoped write set is empty.
  CHECK(has_tool(provider.last_request, "read"));
  CHECK(has_tool(provider.last_request, "bash"));
  CHECK(!has_tool(provider.last_request, "write"));
  CHECK(!has_tool(provider.last_request, "edit"));
  CHECK(!approval_called);
  CHECK(!*write_called);
  CHECK(!*bash_called);

  // The design harness follows its model_role when no model is explicit.
  CHECK(provider.last_request.model == "design-model");

  const auto notice_injected = [](const llm::LlmRequest& llm_request) {
    for (const auto& message : llm_request.messages) {
      if (message.content.rfind("[[EPHEMERAL:BRIEF]]", 0) == 0 &&
          message.content.find("[harness:") != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  CHECK(notice_injected(provider.last_request));

  // The switch is recorded in the session.
  const auto path = rpc::find_session_file(workspace.data_dir, session_id);
  const auto saved = kantoku::session::Session::load(path);
  CHECK(saved.has_value());
  if (saved.has_value()) {
    CHECK(kantoku::session::effective_harness(*saved) == "design");
    bool saw_change = false;
    for (const auto& entry : saved->entries()) {
      if (entry.type == kantoku::session::EntryType::HarnessChange) {
        saw_change = true;
      }
    }
    CHECK(saw_change);
  }

  // Second run: no new switch, so no ephemeral notice.
  request.prompt = "more design";
  request.harness.clear();
  const json second = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK(second.value("status", std::string()) == "completed");
  CHECK(!notice_injected(provider.last_request));

  // follow_model_role off keeps the current default model.
  agent::AgentConfig off_config = service.config();
  off_config.harness_switch.follow_model_role = false;
  CHECK(service.update_config(off_config, &error));
  request.prompt = "design without following";
  request.harness = "design";
  const json third = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK(third.value("status", std::string()) == "completed");
  CHECK(provider.last_request.model == "supervisor-model");

  // An explicit model always wins.
  request.model = "explicit-model";
  request.model_explicit = true;
  request.prompt = "explicit model";
  const json fourth = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK(fourth.value("status", std::string()) == "completed");
  CHECK(provider.last_request.model == "explicit-model");

  // The supervisor driver is not wired into the agent service yet.
  request.model.clear();
  request.model_explicit = false;
  request.harness = "supervisor";
  error.clear();
  const json failed = service.prompt(request, {}, &error);
  CHECK(failed.is_null());
  CHECK(error.find("supervisor loop") != std::string::npos);
  dispatcher.set_agent_service(nullptr);
}

void test_file_browser_rpc() {
  Workspace ws = make_workspace("file_browser");
  std::error_code ec;
  fs::create_directories(ws.workspace / "sub", ec);
  {
    std::ofstream out(ws.workspace / "hello.txt", std::ios::binary);
    out << "hello\n";
  }
  {
    std::ofstream out(ws.workspace / "pixel.png", std::ios::binary);
    out << std::string("\x89PNG\r\n\x1a\n", 8);
  }
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  const json roots = result_of(client.call("gui.fs.roots"));
  CHECK(roots.value("ok", false));
  const std::string roots_workspace =
      kantoku::platform::path_to_utf8(kantoku::platform::canonicalize_for_security(
          kantoku::platform::path_from_utf8(
              roots.value("workspace", std::string()))));
  const std::string expected_workspace =
      kantoku::platform::path_to_utf8(
          kantoku::platform::canonicalize_for_security(ws.workspace));
  CHECK_EQ(roots_workspace, expected_workspace);
  CHECK(roots.at("roots").is_array());
  CHECK(roots.contains("home"));

  const json listed = result_of(client.call(
      "gui.fs.list",
      {{"path", kantoku::platform::path_to_utf8(ws.workspace)}}));
  CHECK(listed.value("ok", false));
  CHECK(listed.at("entries").is_array());
  bool saw_dir = false;
  bool saw_file = false;
  for (const auto& entry : listed.at("entries")) {
    const std::string name = entry.value("name", std::string());
    CHECK(!entry.value("modifiedAt", std::string()).empty());
    if (name == "sub") {
      saw_dir = true;
      CHECK(entry.value("kind", std::string()) == "dir");
    } else if (name == "hello.txt") {
      saw_file = true;
      CHECK(entry.value("kind", std::string()) == "file");
      CHECK_EQ(entry.value("size", std::uintmax_t{0}),
               std::uintmax_t{6});
    }
  }
  CHECK(saw_dir);
  CHECK(saw_file);
  if (listed.at("entries").size() >= 2) {
    CHECK(listed.at("entries").at(0).value("kind", std::string()) == "dir");
  }

  const json text = result_of(client.call(
      "gui.fs.read",
      {{"path", kantoku::platform::path_to_utf8(ws.workspace / "hello.txt")}}));
  CHECK(text.value("ok", false));
  CHECK(text.value("kind", std::string()) == "text");
  CHECK(text.value("content", std::string()) == "hello\n");
  CHECK(text.value("name", std::string()) == "hello.txt");
  CHECK(text.value("fullPath", std::string()).find("hello.txt") !=
        std::string::npos);

  const json image = result_of(client.call(
      "gui.fs.read",
      {{"path", kantoku::platform::path_to_utf8(ws.workspace / "pixel.png")}}));
  CHECK(image.value("ok", false));
  CHECK(image.value("kind", std::string()) == "image");
  CHECK(image.value("mime", std::string()) == "image/png");
  CHECK(!image.value("base64", std::string()).empty());

  const json missing = result_of(client.call(
      "gui.fs.read",
      {{"path", kantoku::platform::path_to_utf8(ws.workspace / "missing.txt")}}));
  CHECK(!missing.value("ok", true));
}

void test_session_generate_title_rpc() {
  Workspace ws = make_workspace("session_title");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);
  MockProvider provider;
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.config.roles.router = "router-model";
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const json created =
      result_of(client.call("session.create", {{"purpose", "untitled"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());
  const auto path = rpc::find_session_file(ws.data_dir, session_id);
  auto saved = kantoku::session::Session::load(path);
  CHECK(saved.has_value());
  if (saved.has_value()) {
    saved->append_message("user", "Build a login page");
    CHECK(saved->save());
  }
  const json generated = result_of(client.call(
      "session.generate_title", {{"sessionId", session_id}}));
  CHECK(generated.value("title", std::string()) == "Hello from mock");
  CHECK(provider.last_request.max_tokens >= 1024);
  CHECK(has_event(client.events(), "session.renamed"));
  const json fetched = result_of(
      client.call("session.get", {{"sessionId", session_id}}));
  CHECK(fetched.at("session").value("title", std::string()) ==
        "Hello from mock");
  dispatcher.set_agent_service(nullptr);
}

void test_session_translate_text_async_rpc() {
  Workspace ws = make_workspace("session_translate");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  MockProvider provider;
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const auto created =
      kantoku::session::Session::create_in(ws.data_dir, "Translate session");
  const std::string session_id = created.header().id;
  CHECK(!session_id.empty());

  std::mutex events_mutex;
  std::condition_variable events_cv;
  json done_event;
  json failed_event;
  dispatcher.set_event_sink([&](const json& event) {
    const json params = event.value("params", json::object());
    const std::string type = params.value("type", std::string());
    if (type != "session.translation_done" &&
        type != "session.translation_failed") {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      if (type == "session.translation_done") {
        done_event = params;
      } else {
        failed_event = params;
      }
    }
    events_cv.notify_all();
  });

  const auto response = dispatcher.handle(
      {{"jsonrpc", "2.0"},
       {"id", 1},
       {"method", "session.translate_text"},
       {"params",
        {{"sessionId", session_id},
         {"text", "こんにちは"},
         {"targetLanguage", "en"}}}});
  CHECK(response.has_value());
  const json pending = result_of(*response);
  CHECK_EQ(pending.value("status", std::string()), std::string("pending"));
  const std::string translation_id =
      pending.value("translationId", std::string());
  CHECK(!translation_id.empty());
  {
    std::unique_lock<std::mutex> lock(events_mutex);
    CHECK(events_cv.wait_for(
        lock, std::chrono::seconds(10),
        [&] { return done_event.is_object() || failed_event.is_object(); }));
  }
  CHECK(done_event.is_object());
  CHECK(!failed_event.is_object());
  CHECK_EQ(done_event.value("translationId", std::string()), translation_id);
  CHECK_EQ(done_event.value("translation", std::string()),
           std::string("Hello from mock"));
  CHECK_EQ(done_event.value("sessionId", std::string()), session_id);
  CHECK(provider.last_request.system.find("translate") != std::string::npos ||
        provider.last_request.system.find("Translate") != std::string::npos);
  dispatcher.set_agent_service(nullptr);
}

void test_session_paraphrase_and_proofread_async_rpc() {
  Workspace ws = make_workspace("session_paraphrase_proofread");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  MockProvider provider;
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const auto created =
      kantoku::session::Session::create_in(ws.data_dir, "Transform session");
  const std::string session_id = created.header().id;
  CHECK(!session_id.empty());

  std::mutex events_mutex;
  std::condition_variable events_cv;
  json done_event;
  json failed_event;
  dispatcher.set_event_sink([&](const json& event) {
    const json params = event.value("params", json::object());
    const std::string type = params.value("type", std::string());
    if (type != "session.paraphrase_done" &&
        type != "session.paraphrase_failed" &&
        type != "session.proofread_done" &&
        type != "session.proofread_failed") {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      if (type.size() >= 5 && type.compare(type.size() - 5, 5, "_done") == 0) {
        done_event = params;
      } else {
        failed_event = params;
      }
    }
    events_cv.notify_all();
  });

  auto wait_for_event = [&](const std::string& done_type) {
    std::unique_lock<std::mutex> lock(events_mutex);
    CHECK(events_cv.wait_for(
        lock, std::chrono::seconds(10),
        [&] { return done_event.is_object() || failed_event.is_object(); }));
    if (!done_event.is_object()) {
      return json();
    }
    CHECK_EQ(done_event.value("type", std::string()), done_type);
    return done_event;
  };

  const auto paraphrase_response = dispatcher.handle(
      {{"jsonrpc", "2.0"},
       {"id", 1},
       {"method", "session.paraphrase_text"},
       {"params",
        {{"sessionId", session_id},
         {"text", "こんにちは"},
         {"targetLanguage", "en"}}}});
  CHECK(paraphrase_response.has_value());
  if (paraphrase_response.has_value()) {
    const json pending = result_of(*paraphrase_response);
    CHECK_EQ(pending.value("status", std::string()), std::string("pending"));
    const std::string paraphrase_id =
        pending.value("paraphraseId", std::string());
    CHECK(!paraphrase_id.empty());
    const json done = wait_for_event("session.paraphrase_done");
    CHECK(done.is_object());
    if (done.is_object()) {
      CHECK_EQ(done.value("paraphraseId", std::string()), paraphrase_id);
      CHECK_EQ(done.value("paraphrase", std::string()),
               std::string("Hello from mock"));
      CHECK_EQ(done.value("text", std::string()),
               std::string("Hello from mock"));
      CHECK_EQ(done.value("sessionId", std::string()), session_id);
    }
    CHECK(provider.last_request.system.find("paraphrase") !=
              std::string::npos ||
          provider.last_request.system.find("Paraphrase") != std::string::npos);
    CHECK(provider.last_request.system.find("Translate") != std::string::npos ||
          provider.last_request.system.find("translate") != std::string::npos);
  }

  {
    std::lock_guard<std::mutex> lock(events_mutex);
    done_event = json();
    failed_event = json();
  }
  const auto proofread_response = dispatcher.handle(
      {{"jsonrpc", "2.0"},
       {"id", 2},
       {"method", "session.proofread_text"},
       {"params",
        {{"sessionId", session_id},
         {"text", "fix teh typo"}}}});
  CHECK(proofread_response.has_value());
  if (proofread_response.has_value()) {
    const json pending = result_of(*proofread_response);
    CHECK_EQ(pending.value("status", std::string()), std::string("pending"));
    const std::string proofread_id =
        pending.value("proofreadId", std::string());
    CHECK(!proofread_id.empty());
    const json done = wait_for_event("session.proofread_done");
    CHECK(done.is_object());
    if (done.is_object()) {
      CHECK_EQ(done.value("proofreadId", std::string()), proofread_id);
      CHECK_EQ(done.value("proofread", std::string()),
               std::string("Hello from mock"));
      CHECK_EQ(done.value("corrected", std::string()),
               std::string("Hello from mock"));
      CHECK_EQ(done.value("text", std::string()),
               std::string("Hello from mock"));
      CHECK_EQ(done.value("sessionId", std::string()), session_id);
    }
    CHECK(provider.last_request.system.find("proofread") !=
              std::string::npos ||
          provider.last_request.system.find("Proofread") != std::string::npos);
    CHECK(!provider.last_request.messages.empty());
    if (!provider.last_request.messages.empty()) {
      CHECK(provider.last_request.messages.front().content.find(
                "fix teh typo") != std::string::npos);
    }
  }
  dispatcher.set_agent_service(nullptr);
}

// Provider that blocks every stream until the test releases the gate. Used to
// verify that two different sessions can run concurrently while the same
// session rejects a second parallel prompt.
class ConcurrentGateProvider final : public llm::ILlmProvider {
 public:
  llm::ProviderKind kind() const override { return llm::ProviderKind::OpenAi; }

  llm::StreamResult stream(const llm::LlmRequest& request,
                           const llm::EventCallback& on_event,
                           const llm::AbortPredicate& is_cancelled) override {
    (void)is_cancelled;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      entered_.insert(request.session_id);
      ++active_;
      max_active_ = std::max(max_active_, active_);
      cv_.notify_all();
      cv_.wait_for(lock, std::chrono::seconds(10),
                   [this] { return release_; });
      --active_;
    }
    if (on_event) {
      on_event(llm::LlmEvent::make_text("reply:" + request.session_id));
      on_event(llm::LlmEvent::make_done());
    }
    llm::StreamResult result;
    result.status = llm::StreamStatus::Completed;
    return result;
  }

  bool wait_for_entered(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [this, count] { return entered_.size() >= count; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      release_ = true;
    }
    cv_.notify_all();
  }

  int max_active() {
    std::lock_guard<std::mutex> lock(mutex_);
    return max_active_;
  }

  int active_count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::set<std::string> entered_;
  bool release_ = false;
  int active_ = 0;
  int max_active_ = 0;
};

// Provider that lets each individual stream call be released independently.
// Used to finish a background run while another foreground run for the same
// session is still blocked.
class SelectiveGateProvider final : public llm::ILlmProvider {
 public:
  llm::ProviderKind kind() const override { return llm::ProviderKind::OpenAi; }

  llm::StreamResult stream(const llm::LlmRequest& request,
                           const llm::EventCallback& on_event,
                           const llm::AbortPredicate& is_cancelled) override {
    (void)request;
    (void)is_cancelled;
    int index = 0;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      index = ++calls_;
      entered_.insert(index);
      cv_.notify_all();
      cv_.wait_for(lock, std::chrono::seconds(10),
                   [this, index] { return released_.count(index) > 0; });
    }
    if (on_event) {
      on_event(llm::LlmEvent::make_text("reply-" + std::to_string(index)));
      on_event(llm::LlmEvent::make_done());
    }
    llm::StreamResult result;
    result.status = llm::StreamStatus::Completed;
    return result;
  }

  bool wait_for_entered(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5), [this, count] {
      return entered_.size() >= count;
    });
  }

  void release_call(int index) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_.insert(index);
    }
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::set<int> entered_;
  std::set<int> released_;
  int calls_ = 0;
};

class BlockingCompactor final : public agent::ICompactor {
 public:
  agent::CompactionOutcome compact(
      const agent::CompactionRequest& request) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      entered_ = true;
    }
    cv_.notify_all();
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait_for(lock, std::chrono::seconds(5),
                   [this] { return release_; });
    }
    agent::CompactionOutcome outcome;
    outcome.compacted = true;
    outcome.summary = "blocked summary";
    outcome.first_kept_entry_id = request.history.empty()
                                      ? std::string()
                                      : request.history.back().entry_id;
    outcome.tokens_before = 100;
    outcome.tokens_after = 10;
    return outcome;
  }

  bool wait_entered() {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [this] { return entered_; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      release_ = true;
    }
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool entered_ = false;
  bool release_ = false;
};

class CancellableBlockingProvider final : public llm::ILlmProvider {
 public:
  llm::ProviderKind kind() const override { return llm::ProviderKind::OpenAi; }

  llm::StreamResult stream(const llm::LlmRequest& request,
                           const llm::EventCallback& on_event,
                           const llm::AbortPredicate& is_cancelled) override {
    (void)request;
    (void)on_event;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      entered_ = true;
    }
    cv_.notify_all();
    while (!(is_cancelled && is_cancelled())) {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait_for(lock, std::chrono::milliseconds(2));
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cancelled_ = true;
    }
    cv_.notify_all();
    llm::StreamResult result;
    result.status = llm::StreamStatus::Canceled;
    return result;
  }

  bool wait_entered() {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [this] { return entered_; });
  }

  bool observed_cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool entered_ = false;
  bool cancelled_ = false;
};

void test_summarize_drains_pending_background_result() {
  Workspace ws = make_workspace("summarize_drain");
  const auto session =
      kantoku::session::Session::create_in(ws.data_dir, "Summarize drain");
  const std::string session_id = session.header().id;
  CHECK(!session_id.empty());
  const auto path = rpc::find_session_file(ws.data_dir, session_id);
  auto saved = kantoku::session::Session::load(path);
  CHECK(saved.has_value());
  if (saved.has_value()) {
    for (int i = 0; i < 6; ++i) {
      saved->append_message(i % 2 == 0 ? "user" : "assistant",
                            "history " + std::to_string(i) + "\n" +
                                std::string(40, static_cast<char>('a' + i)));
    }
    CHECK(saved->save());
  }

  auto provider = std::make_shared<ConcurrentGateProvider>();
  BlockingCompactor compactor;
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider = provider;
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  options.compactor = &compactor;
  rpc::SessionAgentService service(std::move(options));

  rpc::AgentPromptRequest request;
  request.session_id = session_id;
  request.prompt = "background me";
  json first_response;
  std::string first_error;
  std::thread first_thread([&] {
    first_response = service.prompt(request, {}, &first_error);
  });
  CHECK(provider->wait_for_entered(1));
  std::string background_error;
  const json background = service.background(session_id, &background_error);
  CHECK(background.is_object());
  CHECK(background_error.empty());
  first_thread.join();
  CHECK(first_error.empty());

  json summary;
  std::string summary_error;
  std::thread summary_thread([&] {
    summary = service.summarize_context(session_id, &summary_error);
  });
  CHECK(compactor.wait_entered());

  // The background run finishes while summarization is still in progress.
  provider->release();
  bool background_finished = false;
  for (int i = 0; i < 500; ++i) {
    if (service.status().value("backgroundRuns", json::array()).empty()) {
      background_finished = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(background_finished);

  const auto during = kantoku::session::Session::load(path);
  bool during_has_background = false;
  if (during.has_value()) {
    for (const auto& entry : during->entries()) {
      if (entry.type == kantoku::session::EntryType::SessionInput &&
          entry.value.value("port", std::string()) == "background") {
        during_has_background = true;
      }
    }
  }
  CHECK(!during_has_background);

  compactor.release();
  summary_thread.join();
  CHECK(summary_error.empty());
  CHECK(summary.is_object());
  CHECK(summary.value("ok", false));

  const auto after = kantoku::session::Session::load(path);
  bool has_background = false;
  if (after.has_value()) {
    for (const auto& entry : after->entries()) {
      if (entry.type != kantoku::session::EntryType::SessionInput) continue;
      if (entry.value.value("port", std::string()) != "background") continue;
      const std::string content =
          entry.value.value("content", std::string());
      if (content.find("[BACKGROUND TASK COMPLETED]") != std::string::npos) {
        has_background = true;
      }
    }
  }
  CHECK(has_background);
}

void test_translation_cancel_on_shutdown() {
  Workspace ws = make_workspace("translation_cancel");
  auto provider = std::make_shared<CancellableBlockingProvider>();
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider = provider;
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  auto service = std::make_unique<rpc::SessionAgentService>(std::move(options));

  int events = 0;
  std::string error;
  const std::string translation_id = service->translate_text_async(
      "hello", "en", rpc::SessionTitleOptions{},
      [&](const std::string& type, nlohmann::json params) {
        (void)type;
        (void)params;
        ++events;
      },
      &error);
  CHECK(!translation_id.empty());
  CHECK(error.empty());
  CHECK(provider->wait_entered());

  const auto started = std::chrono::steady_clock::now();
  service.reset();
  const auto elapsed = std::chrono::steady_clock::now() - started;
  CHECK(elapsed < std::chrono::seconds(2));
  CHECK(provider->observed_cancel());
  CHECK_EQ(events, 0);
}

void test_session_summarize_context_rpc() {
  Workspace ws = make_workspace("session_summarize");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);
  MockProvider provider;
  agent::HybridCompactionConfig compaction_config;
  compaction_config.keep_recent_messages = 1;
  compaction_config.max_summary_lines = 10;
  compaction_config.max_message_lines = 2;
  compaction_config.max_message_bytes = 80;
  agent::HybridCompactor compactor(compaction_config, nullptr);

  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.config.compaction.keep_recent_messages = 1;
  options.compactor = &compactor;
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const json created =
      result_of(client.call("session.create", {{"purpose", "summarize"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());
  const auto path = rpc::find_session_file(ws.data_dir, session_id);
  auto saved = kantoku::session::Session::load(path);
  CHECK(saved.has_value());
  if (saved.has_value()) {
    for (int i = 0; i < 6; ++i) {
      saved->append_message(
          i % 2 == 0 ? "user" : "assistant",
          "message " + std::to_string(i) + "\n" +
              std::string(40, static_cast<char>('a' + i)));
    }
    CHECK(saved->save());
  }

  const json result = result_of(client.call(
      "session.summarize_context", {{"sessionId", session_id}}));
  CHECK(result.value("ok", false));
  CHECK(!result.value("summary", std::string()).empty());
  CHECK(result.value("tokensBefore", 0) > result.value("tokensAfter", 0));
  CHECK(has_event(client.events(), "session.compacted"));

  const auto after = kantoku::session::Session::load(path);
  CHECK(after.has_value());
  bool wrote_tokens_after = false;
  if (after.has_value()) {
    for (const auto& entry : after->entries()) {
      if (entry.value.value("type", std::string()) == "compaction" &&
          entry.value.value("tokensAfter", 0) > 0) {
        wrote_tokens_after = true;
      }
    }
  }
  CHECK(wrote_tokens_after);
  dispatcher.set_agent_service(nullptr);
}

void test_topic_shift_rpc() {
  Workspace ws = make_workspace("topic");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  std::vector<std::string> harness_errors;
  const kantoku::harness::HarnessRegistry registry =
      kantoku::harness::HarnessRegistry::load(
          {ws.data_dir, ws.workspace, true}, &harness_errors);
  CHECK(harness_errors.empty());

  MockProvider provider;
  provider.classify_response =
      R"({"decision":"new_session","harness":"design","title":"Auth redesign","confidence":0.92})";

  kantoku::tools::ToolRegistry tools;
  {
    kantoku::tools::ToolDefinition definition;
    definition.name = "read";
    definition.description = "read";
    tools.add(std::move(definition));
  }

  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.config.roles.default_model = "default-model";
  options.config.roles.router = "router-model";
  options.config.topic_shift.min_input_chars = 5;
  options.config.topic_shift.threshold = 0.7;
  options.tools = tools;
  options.harness_registry = registry;
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const json created =
      result_of(client.call("session.create", {{"purpose", "parent work"}}));
  const std::string parent_id = created.value("sessionId", std::string());
  CHECK(!parent_id.empty());

  // Two real user turns are required before the classifier is consulted.
  {
    const auto path = rpc::find_session_file(ws.data_dir, parent_id);
    auto saved = kantoku::session::Session::load(path);
    CHECK(saved.has_value());
    if (saved.has_value()) {
      saved->append_message("user", "first request");
      saved->append_message("assistant", "done");
      saved->append_message("user", "second request");
      CHECK(saved->save());
      // Keep the dispatcher's in-memory copy in sync with the file.
      dispatcher.sessions().attach_root(*saved, "parent work");
    }
  }

  const auto classifier_calls = [&provider]() {
    int count = 0;
    for (const auto& request : provider.requests) {
      if (request.system.find("topic-shift classifier") != std::string::npos) {
        ++count;
      }
    }
    return count;
  };

  const std::string long_prompt =
      "Please redesign the authentication module from scratch";
  const json proposed = result_of(client.call(
      "agent.prompt", {{"sessionId", parent_id}, {"prompt", long_prompt}}));
  CHECK(proposed.value("status", std::string()) == "topic_shift_proposed");
  CHECK(proposed.at("proposal").value("harness", std::string()) == "design");
  CHECK(proposed.at("proposal").value("title", std::string()) ==
        "Auth redesign");
  const std::string proposal_id =
      proposed.at("proposal").value("proposalId", std::string());
  CHECK(!proposal_id.empty());
  CHECK(has_event(client.events(), "session.topic_shift_proposed"));
  CHECK(!has_event(client.events(), "agent.done"));
  CHECK_EQ(classifier_calls(), 1);
  CHECK_EQ(provider.last_request.model, std::string("router-model"));

  // Accept: a child session is created with the proposal's harness/title and
  // the original prompt runs there.
  const json accepted = result_of(client.call(
      "session.topic_shift.resolve",
      {{"proposalId", proposal_id}, {"accept", true}}));
  CHECK(accepted.value("status", std::string()) == "completed");
  CHECK(accepted.value("accepted", false));
  const std::string child_id = accepted.value("sessionId", std::string());
  CHECK(!child_id.empty());
  CHECK(child_id != parent_id);

  const auto child = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, child_id));
  CHECK(child.has_value());
  if (child.has_value()) {
    CHECK_EQ(child->header().parentSessionId, parent_id);
    CHECK_EQ(child->header().harness, std::string("design"));
    CHECK_EQ(child->header().title, std::string("Auth redesign"));
    bool saw_prompt = false;
    for (const auto& entry : child->entries()) {
      if (entry.type == kantoku::session::EntryType::Message &&
          entry.value.value("role", std::string()) == "user" &&
          entry.value.contains("content") &&
          entry.value.at("content").is_string() &&
          entry.value.at("content").get<std::string>() == long_prompt) {
        saw_prompt = true;
      }
    }
    CHECK(saw_prompt);
  }

  const auto parent = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, parent_id));
  CHECK(parent.has_value());
  if (parent.has_value()) {
    bool saw_label = false;
    for (const auto& entry : parent->entries()) {
      if (entry.type == kantoku::session::EntryType::Label &&
          entry.value.value("targetId", std::string()) == child_id) {
        saw_label = true;
      }
    }
    CHECK(saw_label);
  }

  // Unparent: the move must clear the child's header link too, or the
  // session re-attaches to its old parent the next time it is loaded.
  result_of(client.call(
      "session.move",
      {{"sessionId", child_id}, {"projectId", ""}, {"approved", true}}));
  const auto detached = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, child_id));
  CHECK(detached.has_value());
  if (detached.has_value()) {
    CHECK(detached->header().parentSessionId.empty());
  }

  // Reject: the prompt runs in the current session and starts the cooldown.
  const json proposed_again = result_of(client.call(
      "agent.prompt",
      {{"sessionId", parent_id}, {"prompt", long_prompt + " again"}}));
  CHECK(proposed_again.value("status", std::string()) ==
        "topic_shift_proposed");
  const int classifier_before = classifier_calls();
  const json rejected = result_of(client.call(
      "session.topic_shift.resolve",
      {{"proposalId",
        proposed_again.at("proposal").value("proposalId", std::string())},
       {"accept", false}}));
  CHECK(rejected.value("status", std::string()) == "completed");
  CHECK(!rejected.value("accepted", true));
  CHECK_EQ(rejected.value("sessionId", std::string()), parent_id);

  // Cooldown: the next prompt runs in place without calling the classifier.
  const json after_reject = result_of(client.call(
      "agent.prompt",
      {{"sessionId", parent_id}, {"prompt", long_prompt + " next"}}));
  CHECK(after_reject.value("status", std::string()) == "completed");
  CHECK_EQ(after_reject.value("sessionId", std::string()), parent_id);
  CHECK_EQ(classifier_calls(), classifier_before);

  dispatcher.set_agent_service(nullptr);
}

void test_approvals_and_mcp(rpc::RpcDispatcher& dispatcher,
                            RpcClient& client) {
  const json empty = result_of(client.call("approval.list"));
  CHECK(empty.at("pending").empty());

  kantoku::supervisor::ApprovalRequest request;
  request.id = "A-1";
  request.tool = "exec";
  request.arguments = {{"command", "rm -rf build"}};
  request.reason = "destructive";
  request.session_id = "sess-test";
  const auto outcome = dispatcher.approvals().request(request);
  CHECK(outcome == kantoku::supervisor::ApprovalOutcome::Pending);

  const json pending = result_of(client.call("approval.list"));
  CHECK(pending.at("pending").size() == 1);
  CHECK(pending.at("pending").front().value("tool", std::string()) == "exec");

  const json decided = result_of(
      client.call("approval.decide",
                  {{"approvalId", "A-1"}, {"decision", "denied"}}));
  CHECK(decided.value("decision", std::string()) == "denied");
  CHECK(has_event(client.events(), "approval.decided"));

  const json after = result_of(client.call("approval.list"));
  CHECK(after.at("pending").empty());
  CHECK(after.at("decided").size() == 1);

  CHECK(error_code(client.call("approval.decide",
                               {{"approvalId", "missing"},
                                {"decision", "approved"}})) == -32001);

  // No MCP manager was configured for this dispatcher.
  CHECK(error_code(client.call("mcp.list")) == -32003);
}

void test_session_command_run_rpc() {
  Workspace ws = make_workspace("command-run");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  auto session = kantoku::session::Session::create_in(
      ws.data_dir, "Command suggestion",
      kantoku::platform::path_to_utf8(ws.workspace));
  const std::string session_id = session.header().id;
  const std::string suggestion_id = session.append_command_suggestion(
      "echo hello-from-card", kantoku::platform::path_to_utf8(ws.workspace),
      "test", "bash");

  const json result = result_of(client.call(
      "session.command.run",
      {{"sessionId", session_id}, {"suggestionId", suggestion_id}}));
  CHECK(result.value("ok", false));
  CHECK_EQ(result.value("exitCode", -1), 0);
  CHECK(!result.value("timedOut", true));
  CHECK(result.value("output", std::string()).find("hello-from-card") !=
        std::string::npos);
  CHECK_EQ(result.value("cwd", std::string()),
           kantoku::platform::path_to_utf8(
               kantoku::platform::canonicalize_for_security(ws.workspace)));

  const json missing = client.call(
      "session.command.run",
      {{"sessionId", session_id}, {"suggestionId", "missing"}});
  CHECK(error_code(missing) == -32001);

  // A non-suggestion entry cannot be executed through this method.
  const std::string message_id = session.append_message("user", "hello");
  const json not_a_suggestion = client.call(
      "session.command.run",
      {{"sessionId", session_id}, {"suggestionId", message_id}});
  CHECK(error_code(not_a_suggestion) == -32001);
}

void test_session_command_approval_rpc() {
  Workspace ws = make_workspace("command-approval");
  std::error_code code;
  fs::create_directories(ws.workspace, code);
  fs::create_directories(ws.data_dir, code);
  {
    std::ofstream out(ws.workspace / "victim.txt", std::ios::binary);
    out << "victim";
  }

#ifdef _WIN32
  const std::string delete_command = "Remove-Item -Recurse -Force victim.txt";
#else
  const std::string delete_command = "rm -rf victim.txt";
#endif

  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  MockProvider provider;
  provider.tool_calls.push_back(
      {"call-rm", "bash", json{{"command", delete_command}}.dump()});

  std::vector<std::string> harness_errors;
  const kantoku::harness::HarnessRegistry registry =
      kantoku::harness::HarnessRegistry::load(
          {ws.data_dir, ws.workspace, true}, &harness_errors);
  CHECK(harness_errors.empty());
  kantoku::tools::ToolRegistry tools;
  kantoku::tools::BuiltinToolOptions builtin_options;
  builtin_options.skills_dir = ws.data_dir / "skills";
  kantoku::tools::register_builtin_tools(tools, builtin_options);

  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider =
      std::shared_ptr<llm::ILlmProvider>(&provider, [](llm::ILlmProvider*) {});
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  options.tools = tools;
  options.harness_registry = registry;
  rpc::SessionAgentService service(std::move(options));
  dispatcher.set_agent_service(&service);

  const auto created = kantoku::session::Session::create_in(
      ws.data_dir, "Command approval",
      kantoku::platform::path_to_utf8(ws.workspace));
  const std::string session_id = created.header().id;

  std::mutex events_mutex;
  std::condition_variable events_cv;
  std::vector<json> events;
  dispatcher.set_event_sink([&](const json& event) {
    {
      std::lock_guard<std::mutex> lock(events_mutex);
      events.push_back(event);
    }
    events_cv.notify_all();
  });

  json prompt_response;
  std::thread prompt_thread([&] {
    const auto response = dispatcher.handle(
        {{"jsonrpc", "2.0"},
         {"id", 501},
         {"method", "agent.prompt"},
         {"params", {{"sessionId", session_id}, {"prompt", "clean up"}}}});
    if (response.has_value()) {
      prompt_response = *response;
    }
  });

  json suggestion_event;
  {
    std::unique_lock<std::mutex> lock(events_mutex);
    CHECK(events_cv.wait_for(lock, std::chrono::seconds(10), [&] {
      for (const auto& event : events) {
        const json params = event.value("params", json::object());
        if (params.value("type", std::string()) ==
            "agent.command_suggestion") {
          suggestion_event = params;
          return true;
        }
      }
      return false;
    }));
  }
  CHECK(suggestion_event.is_object());
  const std::string suggestion_id =
      suggestion_event.value("suggestionId", std::string());
  CHECK(!suggestion_id.empty());
  CHECK(suggestion_event.value("requiresApproval", false));
  CHECK(std::filesystem::exists(ws.workspace / "victim.txt"));

  // The decision RPC may race with the event emission by a few microseconds.
  json decided;
  for (int attempt = 0; attempt < 40; ++attempt) {
    if (const auto response = dispatcher.handle(
            {{"jsonrpc", "2.0"},
             {"id", 502},
             {"method", "session.command.decide"},
             {"params", {{"sessionId", session_id},
                         {"suggestionId", suggestion_id},
                         {"decision", "always"}}}});
        response.has_value()) {
      decided = *response;
      if (!decided.contains("error")) {
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(decided.is_object());
  CHECK(!decided.contains("error"));
  if (decided.contains("result")) {
    CHECK_EQ(decided.at("result").value("decision", std::string()),
             std::string("always"));
  }

  prompt_thread.join();
  CHECK(prompt_response.is_object());
  CHECK(!prompt_response.contains("error"));
  if (prompt_response.contains("result")) {
    CHECK_EQ(prompt_response.at("result").value("status", std::string()),
             std::string("completed"));
  }
  CHECK(!std::filesystem::exists(ws.workspace / "victim.txt"));

  const json missing_decision = dispatcher
                                    .handle({{"jsonrpc", "2.0"},
                                             {"id", 503},
                                             {"method",
                                              "session.command.decide"},
                                             {"params",
                                              {{"sessionId", session_id},
                                               {"suggestionId", "missing"},
                                               {"decision", "approved"}}}})
                                    .value_or(json());
  CHECK(error_code(missing_decision) == -32001);

  const auto saved =
      kantoku::session::Session::load(rpc::find_session_file(ws.data_dir,
                                                             session_id));
  CHECK(saved.has_value());
  if (saved.has_value()) {
    int suggestions = 0;
    int decisions = 0;
    for (const auto& entry : saved->entries()) {
      if (entry.type == kantoku::session::EntryType::CommandSuggestion) {
        ++suggestions;
        CHECK(entry.value.value("requiresApproval", false));
      } else if (entry.type ==
                 kantoku::session::EntryType::CommandDecision) {
        ++decisions;
        CHECK_EQ(entry.value.value("decision", std::string()),
                 std::string("always"));
      }
    }
    CHECK_EQ(suggestions, 1);
    CHECK_EQ(decisions, 1);
  }
  {
    CHECK(!fs::exists(ws.data_dir / "command-allowlist.json"));
    std::ifstream allowlist(ws.root / "config" / "command-allowlist.json");
    CHECK(allowlist.good());
    const json document = json::parse(allowlist);
    CHECK(document.contains("workspaces") &&
          document.at("workspaces").is_object());
    bool found_command = false;
    for (const auto& [ws_key, cmds] : document.at("workspaces").items()) {
      (void)ws_key;
      if (cmds.is_array() && cmds.size() == 1 &&
          cmds.at(0).get<std::string>() == delete_command) {
        found_command = true;
      }
    }
    CHECK(found_command);
  }

  // Once always-allowed, the same command runs without an approval card.
  {
    std::ofstream out(ws.workspace / "victim.txt", std::ios::binary);
    out << "victim2";
  }
  provider.calls = 0;
  provider.tool_calls.clear();
  provider.tool_calls.push_back(
      {"call-rm2", "bash", json{{"command", delete_command}}.dump()});
  const auto second_response = dispatcher.handle(
      {{"jsonrpc", "2.0"},
       {"id", 504},
       {"method", "agent.prompt"},
       {"params", {{"sessionId", session_id}, {"prompt", "clean up again"}}}});
  CHECK(second_response.has_value());
  if (second_response.has_value()) {
    CHECK(!second_response->contains("error"));
    CHECK_EQ(second_response->at("result").value("status", std::string()),
             std::string("completed"));
  }
  CHECK(!std::filesystem::exists(ws.workspace / "victim.txt"));

  const auto after = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, session_id));
  CHECK(after.has_value());
  if (after.has_value()) {
    int suggestions = 0;
    for (const auto& entry : after->entries()) {
      if (entry.type == kantoku::session::EntryType::CommandSuggestion) {
        ++suggestions;
      }
    }
    CHECK_EQ(suggestions, 1);
  }
  dispatcher.set_agent_service(nullptr);
}

void test_catalog_rpc() {
#ifdef KANTOKU_FAKE_LOADER_EXE
  Workspace ws = make_workspace("catalog");
  rpc::RpcDispatcherOptions options = dispatcher_options(ws);
  options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(options);
  RpcClient client(dispatcher);

  const fs::path config_dir = ws.root / "config";
  std::error_code code;
  fs::create_directories(config_dir, code);
  const fs::path loaders_path = config_dir / "catalog_loaders.json";
  json defs = {{"schema_version", 1},
               {"loaders", json::array({{{"name", "fake"},
                                          {"program", KANTOKU_FAKE_LOADER_EXE},
                                          {"args", {"--mode", "success"}},
                                          {"enabled", true}}})}};
  {
    std::ofstream out(loaders_path, std::ios::binary | std::ios::trunc);
    out << defs.dump(2) << "\n";
  }

  const json listed = result_of(client.call("catalog.list_loaders"));
  CHECK(listed.value("ok", false));
  CHECK(listed.at("loaders").size() == 1);
  CHECK(listed.at("loaders").front().value("name", std::string()) == "fake");
  CHECK(listed.at("loaders").front().value("providerCount", -1) == 0);

  const json loaded = result_of(client.call("catalog.load", {{"names", {"fake"}}}));
  CHECK(loaded.value("ok", false));
  CHECK(loaded.at("results").size() == 1);
  const json& first = loaded.at("results").front();
  CHECK(first.value("ok", false));
  CHECK(first.value("staged", false));
  CHECK(first.at("diff").at("added").size() == 1);
  CHECK(first.value("providerCount", -1) == 1);
  CHECK(has_event(client.events(), "catalog.progress"));

  const json committed =
      result_of(client.call("catalog.commit", {{"names", {"fake"}}}));
  CHECK(committed.value("ok", false));
  CHECK(committed.at("committed").size() == 1);
  CHECK(committed.value("providerCount", -1) == 1);

  const json after_commit = result_of(client.call("catalog.list_loaders"));
  CHECK(after_commit.value("providerCount", -1) == 1);
  CHECK(after_commit.at("loaders").front().value("providerCount", -1) == 1);
  CHECK(!after_commit.at("loaders").front().at("lastUpdated").is_null());

  // Loading the unchanged catalog again yields an empty diff; discard drops
  // the staged file without touching the live catalog.
  const json again = result_of(client.call("catalog.load", {{"all", true}}));
  CHECK(again.at("results").front().at("diff").at("added").empty());
  const json discarded =
      result_of(client.call("catalog.discard", {{"names", {"fake"}}}));
  CHECK(discarded.at("discarded").size() == 1);

  // A failing loader reports its stderr tail and keeps the old catalog.
  defs["loaders"][0]["args"] = {"--mode", "fail"};
  {
    std::ofstream out(loaders_path, std::ios::binary | std::ios::trunc);
    out << defs.dump(2) << "\n";
  }
  const json failed = result_of(client.call("catalog.load", {{"names", {"fake"}}}));
  CHECK(!failed.value("ok", true));
  CHECK(!failed.at("results").front().value("ok", true));
  CHECK(failed.at("results")
            .front()
            .value("stderrTail", std::string())
            .find("fake loader failure") != std::string::npos);

  const json reloaded = result_of(client.call("catalog.reload"));
  CHECK(reloaded.value("ok", false));
  CHECK(reloaded.value("providerCount", -1) == 1);

  // The onboarding methods are registered on the dispatcher too.
  const std::vector<std::string> names = dispatcher.method_names();
  for (const char* method :
       {"catalog.providers", "catalog.open_key_page", "catalog.set_key",
        "catalog.delete_key", "catalog.probe", "catalog.use",
        "provider.list", "provider.resolve"}) {
    CHECK(std::find(names.begin(), names.end(), method) != names.end());
  }
#endif
}

// secrets.migrate_credentials moves a legacy cred:kantoku-<id> spec into the
// plain-JSON key store, rewrites config.json and only then deletes the
// credential. The response never carries the key.
void test_secrets_migration_rpc() {
  Workspace ws = make_workspace("secrets-migration");
  rpc::RpcDispatcherOptions options = dispatcher_options(ws);
  options.secrets_dir = ws.root / "private";

  std::map<std::string, std::string> credentials = {
      {"kantoku-openai", "legacy-secret"}};
  int erase_calls = 0;
  options.credential_read =
      [&credentials](std::string_view target) -> std::optional<std::string> {
    const auto found = credentials.find(std::string(target));
    if (found == credentials.end()) {
      return std::nullopt;
    }
    return found->second;
  };
  options.credential_erase = [&credentials, &erase_calls](
                                 std::string_view target) {
    ++erase_calls;
    return credentials.erase(std::string(target)) > 0;
  };

  rpc::RpcDispatcher dispatcher(options);
  RpcClient client(dispatcher);

  std::error_code code;
  fs::create_directories(ws.data_dir, code);
  {
    std::ofstream out(ws.data_dir / "config.json", std::ios::binary);
    out << json({{"provider", {{"apiKeySpec", "cred:kantoku-openai"}}}}).dump(2)
        << "\n";
  }

  const std::vector<std::string> names = dispatcher.method_names();
  CHECK(std::find(names.begin(), names.end(), "secrets.migrate_credentials") !=
        names.end());

  const json migrated = result_of(client.call("secrets.migrate_credentials"));
  CHECK(migrated.value("ok", false));
  CHECK_EQ(migrated.value("migrated", 0), 1);
  CHECK(migrated.dump().find("legacy-secret") == std::string::npos);
  CHECK_EQ(erase_calls, 1);
  CHECK(credentials.empty());

  {
    std::ifstream in(options.secrets_dir / "api_keys.json");
    const json keys = json::parse(in);
    CHECK_EQ(keys.at("keys").value("openai", std::string()),
             std::string("legacy-secret"));
  }
  {
    std::ifstream in(ws.data_dir / "config.json");
    const json config = json::parse(in);
    CHECK_EQ(config.at("provider").value("apiKeySpec", std::string()),
             std::string("key:openai"));
  }

  // Running it again is a no-op.
  const json again = result_of(client.call("secrets.migrate_credentials"));
  CHECK(again.value("ok", false));
  CHECK_EQ(again.value("migrated", -1), 0);
}

// Scripted HTTP client for the capability probe: each send consumes the next
// response; the last one repeats. Records every request for assertions.
class ScriptedProbeHttp final : public kantoku::platform::IHttpClient {
 public:
  struct Reply {
    int status = 200;
    std::string body;
    std::string error;
  };
  std::vector<Reply> replies;
  std::vector<kantoku::platform::HttpRequest> requests;

  kantoku::platform::HttpResponse send(
      const kantoku::platform::HttpRequest& request) override {
    requests.push_back(request);
    const Reply& reply = next();
    kantoku::platform::HttpResponse response;
    response.status_code = reply.status;
    response.body = reply.body;
    response.error = reply.error;
    return response;
  }

  kantoku::platform::HttpResponse send_stream(
      const kantoku::platform::HttpRequest& request,
      const kantoku::platform::StreamCallback& on_chunk,
      const kantoku::platform::AbortPredicate& is_cancelled) override {
    requests.push_back(request);
    const Reply& reply = next();
    kantoku::platform::HttpResponse response;
    response.status_code = reply.status;
    response.body = reply.body;
    response.error = reply.error;
    if (response.error.empty() && response.status_code >= 200 &&
        response.status_code < 300 && on_chunk) {
      on_chunk(reply.body);
    }
    (void)is_cancelled;
    return response;
  }

 private:
  const Reply& next() {
    if (replies.empty()) {
      static const Reply empty;
      return empty;
    }
    const std::size_t index =
        std::min<std::size_t>(calls_++, replies.size() - 1);
    return replies[index];
  }

  std::size_t calls_ = 0;
};

void test_catalog_onboarding_rpc() {
  Workspace ws = make_workspace("catalog-onboarding");
  const fs::path config_dir = ws.root / "config";
  const fs::path data_dir = ws.root / "data";
  std::error_code code;
  fs::create_directories(config_dir / "catalog", code);
  fs::create_directories(data_dir, code);

  const json fixture = {
      {"schema_version", 1},
      {"providers",
       json::array(
           {{{"id", "alpha"},
             {"name", "Alpha Provider"},
             {"endpoints", {{"openai", "https://alpha.example/v1"},
                            {"anthropic", nullptr}}},
             {"auth",
              {{"type", "bearer"},
               {"env", "KANTOKU_TEST_ALPHA_KEY"},
               {"key_url", "https://alpha.example/keys"},
               {"anonymous", false}}},
             {"limits", {{"rpm", 30}, {"raw", "30 RPM"}}},
             {"models",
              json::array({{{"id", "alpha-1"}, {"ctx", 8192}, {"tools", true}}})},
             {"trust", {{"source", "fixture"}}}},
            {{"id", "beta"},
             {"name", "Beta Anonymous"},
             {"endpoints", {{"openai", nullptr},
                            {"anthropic", "https://beta.example"}}},
             {"auth", {{"type", "bearer"}, {"anonymous", true}}},
             {"models",
              json::array({{{"id", "beta-1"}, {"ctx", 4096},
                            {"tools", false}}})}},
            {{"id", "gamma"},
             {"name", "Gamma Insecure"},
             {"endpoints", {{"openai", "https://gamma.example/v1"},
                            {"anthropic", nullptr}}},
             {"auth", {{"type", "bearer"},
                       {"key_url", "http://insecure.example/key"}}},
             {"models", json::array({{{"id", "gamma-1"}}})}}})}};
  {
    std::ofstream out(config_dir / "catalog" / "fixture.json",
                      std::ios::binary | std::ios::trunc);
    out << fixture.dump(2) << "\n";
  }

  // A pre-existing capability cache entry for another provider must survive a
  // probe (the cache is merged, not replaced).
  {
    std::ofstream out(config_dir / "capability_cache.json",
                      std::ios::binary | std::ios::trunc);
    out << json({{"schema_version", 1},
                 {"providers",
                  {{"other", {{"models", {{"other-1", {{"ok", true}}}}}}}}}})
               .dump(2)
        << "\n";
  }

  std::map<std::string, std::string> keys;
  ScriptedProbeHttp http;
  std::vector<std::string> opened_urls;
  bool applied = false;

  rpc::CatalogRpcOptions options;
  options.config_dir = config_dir;
  options.data_dir = data_dir;
  options.http = &http;
  options.keys.write = [&keys](std::string_view provider_id,
                               std::string_view secret) {
    keys[std::string(provider_id)] = std::string(secret);
    return true;
  };
  options.keys.read =
      [&keys](std::string_view provider_id) -> std::optional<std::string> {
    const auto found = keys.find(std::string(provider_id));
    if (found == keys.end()) {
      return std::nullopt;
    }
    return found->second;
  };
  options.keys.erase = [&keys](std::string_view provider_id) {
    return keys.erase(std::string(provider_id)) > 0;
  };
  options.resolve_secret = [](std::string_view spec)
      -> std::optional<std::string> {
    if (spec == "opencode:opencode") return std::string("opencode-secret");
    if (spec == "opencode:opencode-go") return std::string("opencode-go-secret");
    return std::nullopt;
  };
  options.open_url = [&opened_urls](std::string_view url, std::string*) {
    opened_urls.push_back(std::string(url));
    return true;
  };
  options.apply_provider_config = [&applied](std::string*) {
    applied = true;
    return true;
  };
  rpc::CatalogRpcService service(std::move(options));

  // Provider listing, filters and merged source name.
  json listed = service.providers(json::object());
  CHECK(listed.value("ok", false));
  CHECK(listed.at("providers").size() == 3);
  const json& alpha = listed.at("providers").at(0);
  CHECK(alpha.value("id", std::string()) == "alpha");
  CHECK(alpha.value("source", std::string()) == "fixture");
  CHECK(!alpha.value("hasKey", true));
  CHECK(!alpha.value("envDetected", true));
  CHECK(alpha.at("endpoints").at("openai").is_string());
  CHECK(alpha.at("models").front().value("tools", false));
  CHECK(listed.at("providers").at(1).at("auth").value("anonymous", false));
  CHECK(service.providers({{"filter", "beta"}}).at("providers").size() == 1);
  CHECK(service.providers({{"filter", {{"openaiOnly", true}}}})
            .at("providers")
            .size() == 2);
  CHECK(service.providers({{"filter", {{"anonymous", true}}}})
            .at("providers")
            .size() == 1);
  CHECK(service.providers({{"filter", {{"hasKey", true}}}})
            .at("providers")
            .empty());

  // provider.list merges built-ins and catalog entries into one shape.
  const auto entry_by_id = [](const json& response, const std::string& id) {
    for (const auto& entry : response.at("providers")) {
      if (entry.value("id", std::string()) == id) return entry;
    }
    return json();
  };
  json merged = service.provider_list(json::object());
  CHECK(merged.value("ok", false));
  CHECK_EQ(merged.at("providers").size(), std::size_t{7});  // 4 builtin + 3
  const json opencode_entry = entry_by_id(merged, "opencode");
  CHECK_EQ(opencode_entry.value("origin", std::string()),
           std::string("builtin"));
  CHECK_EQ(opencode_entry.value("kind", std::string()), std::string("openai"));
  CHECK_EQ(opencode_entry.value("baseUrl", std::string()),
           std::string("https://opencode.ai/zen/v1"));
  CHECK_EQ(opencode_entry.value("apiKeySpec", std::string()),
           std::string("opencode:opencode"));
  CHECK_EQ(opencode_entry.at("auth").value("kind", std::string()),
           std::string("opencode"));
  CHECK_EQ(opencode_entry.at("auth").value("status", std::string()),
           std::string("ready"));
  CHECK(opencode_entry.value("usable", false));
  CHECK(!entry_by_id(merged, "openai").value("usable", true));
  CHECK_EQ(entry_by_id(merged, "openai").at("auth").value("kind", std::string()),
           std::string("env"));
  CHECK_EQ(entry_by_id(merged, "anthropic").value("kind", std::string()),
           std::string("anthropic"));

  const json alpha_entry = entry_by_id(merged, "alpha");
  CHECK_EQ(alpha_entry.value("origin", std::string()),
           std::string("catalog:fixture"));
  CHECK_EQ(alpha_entry.value("catalogId", std::string()), std::string("alpha"));
  CHECK_EQ(alpha_entry.value("kind", std::string()), std::string("openai"));
  CHECK(!alpha_entry.value("usable", true));
  CHECK_EQ(alpha_entry.value("unusableReason", std::string()),
           std::string("API key needed"));
  CHECK_EQ(alpha_entry.value("free", std::string()), std::string("full"));
  CHECK_EQ(alpha_entry.at("models").at(0).value("id", std::string()),
           std::string("alpha-1"));
  const json beta_entry = entry_by_id(merged, "beta");
  CHECK_EQ(beta_entry.value("kind", std::string()), std::string("anthropic"));
  CHECK_EQ(beta_entry.value("baseUrl", std::string()),
           std::string("https://beta.example"));
  CHECK(beta_entry.value("usable", false));
  CHECK_EQ(beta_entry.at("auth").value("kind", std::string()),
           std::string("anonymous"));

  // usableOnly hides everything whose auth cannot resolve right now.
  const json usable =
      service.provider_list({{"filter", {{"usableOnly", true}}}});
  CHECK_EQ(usable.at("providers").size(), std::size_t{3});
  CHECK(!entry_by_id(usable, "opencode").is_null());
  CHECK(!entry_by_id(usable, "opencode-go").is_null());
  CHECK(!entry_by_id(usable, "beta").is_null());

  // A built-in id never resolves through the catalog.
  CHECK(!service.resolve_provider({{"providerId", "opencode"}})
             .value("ok", true));
  const json resolved = service.resolve_provider({{"providerId", "beta"}});
  CHECK(resolved.value("ok", false));
  CHECK_EQ(resolved.value("kind", std::string()), std::string("anthropic"));
  CHECK_EQ(resolved.value("baseUrl", std::string()),
           std::string("https://beta.example"));
  CHECK(resolved.value("anonymous", false));

  // Environment detection.
#ifdef _WIN32
  _putenv_s("KANTOKU_TEST_ALPHA_KEY", "env-secret");
#else
  setenv("KANTOKU_TEST_ALPHA_KEY", "env-secret", 1);
#endif
  listed = service.providers(json::object());
  CHECK(listed.at("providers").at(0).value("envDetected", false));
  // Environment detection is only a hint: it never makes a provider usable.
  const json env_listed = service.provider_list(json::object());
  CHECK(entry_by_id(env_listed, "alpha").value("envDetected", false));
  CHECK(!entry_by_id(env_listed, "alpha").value("usable", true));
#ifdef _WIN32
  _putenv_s("KANTOKU_TEST_ALPHA_KEY", "");
#else
  unsetenv("KANTOKU_TEST_ALPHA_KEY");
#endif

  // Key page: https is opened; http is rejected; a missing URL is an error.
  const json opened = service.open_key_page({{"providerId", "alpha"}});
  CHECK(opened.value("ok", false));
  CHECK(opened_urls.size() == 1 &&
        opened_urls.front() == "https://alpha.example/keys");
  // Built-in providers resolve through builtin-providers.json instead of the
  // catalog store.
  const json builtin_opened =
      service.open_key_page({{"providerId", "openai"}});
  CHECK(builtin_opened.value("ok", false));
  CHECK_EQ(builtin_opened.value("url", std::string()),
           std::string("https://platform.openai.com/api-keys"));
  CHECK(opened_urls.size() == 2 &&
        opened_urls.back() == "https://platform.openai.com/api-keys");
  CHECK(!service.open_key_page({{"providerId", "gamma"}}).value("ok", true));
  CHECK(!service.open_key_page({{"providerId", "beta"}}).value("ok", true));
  CHECK(!service.open_key_page({{"providerId", "nope"}}).value("ok", true));

  // Storing a key never echoes it and only lands in the key store.
  const std::string secret = "super-secret-key";
  const json saved =
      service.set_key({{"providerId", "alpha"}, {"key", secret}});
  CHECK(saved.value("ok", false));
  CHECK(saved.value("hasKey", false));
  CHECK(saved.dump().find(secret) == std::string::npos);
  CHECK(keys.at("alpha") == secret);
  CHECK(!service.set_key({{"providerId", "alpha"}, {"key", ""}})
             .value("ok", true));
  CHECK(!service.set_key({{"providerId", "nope"}, {"key", "x"}})
             .value("ok", true));
  listed = service.providers(json::object());
  CHECK(listed.at("providers").at(0).value("hasKey", false));

  // Probe: all four checks hit the provider and the key never leaves the
  // key store / request headers.
  http.replies = {
      {200, R"({"data":[{"id":"alpha-1"}]})", ""},
      {200, R"({"choices":[{"message":{"content":"OK"}}]})", ""},
      {200,
       R"({"choices":[{"message":{"tool_calls":[{"id":"c1","type":"function","function":{"name":"probe_echo","arguments":"{\"value\":\"ok\"}"}}]}}]})",
       ""},
      {200, "data: {\"choices\":[{\"delta\":{\"content\":\"1\"}}]}\n\n", ""},
  };
  const json probed = service.probe({{"providerId", "alpha"}});
  CHECK(probed.value("ok", false));
  CHECK(probed.value("model", std::string()) == "alpha-1");
  CHECK(probed.at("checks").at("models").value("ok", false));
  CHECK(probed.at("checks").at("chat").value("ok", false));
  CHECK(probed.at("checks").at("tools").value("ok", false));
  CHECK(probed.at("checks").at("streaming").value("ok", false));
  CHECK(http.requests.size() == 4);
  CHECK(http.requests.at(0).url == "https://alpha.example/v1/models");
  CHECK(http.requests.at(1).url ==
        "https://alpha.example/v1/chat/completions");
  bool saw_auth = false;
  for (const auto& request : http.requests) {
    for (const auto& [name, value] : request.headers) {
      if (name == "Authorization" && value == "Bearer " + secret) {
        saw_auth = true;
      }
      CHECK(value.find(secret) == std::string::npos || name == "Authorization");
    }
  }
  CHECK(saw_auth);
  const fs::path cache_path = config_dir / "capability_cache.json";
  CHECK(fs::exists(cache_path));
  {
    std::ifstream in(cache_path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    CHECK(text.str().find(secret) == std::string::npos);
    const json cache = json::parse(text.str());
    CHECK(cache.at("providers")
              .at("alpha")
              .at("models")
              .at("alpha-1")
              .value("ok", false));
    CHECK(cache.at("providers").contains("other"));
  }
  listed = service.providers(json::object());
  CHECK(listed.at("providers").at(0).at("capability").is_object());

  // A failing probe reports each check and redacts the key from provider
  // error bodies.
  const json failure_body = {
      {"error", {{"message", "invalid key " + secret}}}};
  http.replies = {{401, failure_body.dump(), ""}};
  const json failed = service.probe({{"providerId", "alpha"}});
  CHECK(!failed.value("ok", true));
  CHECK(!failed.at("checks").at("models").value("ok", true));
  CHECK(failed.at("checks")
            .at("models")
            .value("error", std::string())
            .find(secret) == std::string::npos);
  // A failed probe is a badge only; the saved key keeps the provider usable.
  const json after_failed_probe = service.provider_list(json::object());
  CHECK(entry_by_id(after_failed_probe, "alpha").value("usable", false));

  // Anonymous providers can be probed without a key (the scripted endpoint
  // answers 401 here, but the request is made); a provider that needs a key
  // without one is rejected up front.
  const json beta_probe = service.probe({{"providerId", "beta"}});
  CHECK(beta_probe.contains("checks"));
  CHECK(!beta_probe.value("ok", true));
  const json gamma_probe = service.probe({{"providerId", "gamma"}});
  CHECK(gamma_probe.value("error", std::string())
            .find("no API key") != std::string::npos);

  // Activating a provider writes the same config.json shape as the Provider
  // Setting tab.
  const json used = service.use({{"providerId", "alpha"}});
  CHECK(used.value("ok", false));
  CHECK(used.value("providerKind", std::string()) == "openai");
  CHECK(used.value("model", std::string()) == "alpha-1");
  CHECK(used.value("apiKeySpec", std::string()) == "key:alpha");
  CHECK(used.value("applied", false));
  CHECK(!used.value("needsRestart", true));
  CHECK(applied);
  {
    std::ifstream in(data_dir / "config.json", std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    CHECK(text.str().find(secret) == std::string::npos);
    const json config = json::parse(text.str());
    CHECK(config.at("provider").value("kind", std::string()) == "openai");
    CHECK(config.at("provider").value("baseUrl", std::string()) ==
          "https://alpha.example/v1");
    CHECK(config.at("provider").value("apiKeySpec", std::string()) ==
          "key:alpha");
    CHECK(config.value("model", std::string()) == "alpha-1");
  }
  // Anonymous providers need no key spec at all.
  const json used_beta =
      service.use({{"providerId", "beta"}, {"model", "beta-1"}});
  CHECK(used_beta.value("ok", false));
  CHECK(used_beta.value("providerKind", std::string()) == "anthropic");
  CHECK(used_beta.value("apiKeySpec", std::string()).empty());

  // Removing the key updates the status.
  const json removed = service.delete_key({{"providerId", "alpha"}});
  CHECK(removed.value("ok", false));
  CHECK(removed.value("deleted", false));
  CHECK(keys.find("alpha") == keys.end());
  listed = service.providers(json::object());
  CHECK(!listed.at("providers").at(0).value("hasKey", true));
}

void test_provider_settings_rpc() {
  Workspace ws = make_workspace("provider-settings");
  const fs::path config_dir = ws.root / "config";
  std::error_code code;
  fs::create_directories(config_dir, code);

  std::map<std::string, std::string> keys;
  bool applied = false;
  rpc::CatalogRpcOptions options;
  options.config_dir = config_dir;
  options.data_dir = ws.data_dir;
  options.keys.write = [&keys](std::string_view id, std::string_view secret) {
    keys[std::string(id)] = std::string(secret);
    return true;
  };
  options.keys.read =
      [&keys](std::string_view id) -> std::optional<std::string> {
    const auto found = keys.find(std::string(id));
    if (found == keys.end()) return std::nullopt;
    return found->second;
  };
  options.keys.erase = [&keys](std::string_view id) {
    keys.erase(std::string(id));
    return true;
  };
  options.resolve_secret =
      [&keys](std::string_view spec) -> std::optional<std::string> {
    const std::string value(spec);
    if (value.rfind("key:", 0) == 0) {
      const auto found = keys.find(value.substr(4));
      if (found != keys.end()) return found->second;
    }
    return std::nullopt;
  };
  options.apply_provider_config = [&applied](std::string*) {
    applied = true;
    return true;
  };
  rpc::CatalogRpcService service(std::move(options));

  const json before = service.provider_settings_get({{"providerId", "openai"}});
  CHECK(before.value("ok", false));
  CHECK_EQ(before.value("kind", std::string()), std::string("openai"));
  CHECK(!before.value("baseUrl", std::string()).empty());

  const json saved = service.provider_settings_set(
      {{"providerId", "openai"},
       {"kind", "anthropic"},
       {"baseUrl", "https://settings.example/v1"},
       {"model", "settings-model"},
       {"apiKey", "sk-test"},
       {"applyActive", true}});
  CHECK(saved.value("ok", false));
  CHECK(applied);

  const json after = service.provider_settings_get({{"providerId", "openai"}});
  CHECK_EQ(after.value("kind", std::string()), std::string("anthropic"));
  CHECK_EQ(after.value("baseUrl", std::string()),
           std::string("https://settings.example/v1"));
  CHECK_EQ(after.value("model", std::string()), std::string("settings-model"));
  CHECK(after.value("hasKey", false));

  const json listed = service.provider_list(json::object());
  bool saw_openai = false;
  for (const auto& entry : listed.at("providers")) {
    if (entry.value("id", std::string()) != "openai") continue;
    saw_openai = true;
    CHECK_EQ(entry.value("kind", std::string()), std::string("anthropic"));
    CHECK_EQ(entry.value("baseUrl", std::string()),
             std::string("https://settings.example/v1"));
    CHECK_EQ(entry.value("apiKeySpec", std::string()),
             std::string("key:openai"));
  }
  CHECK(saw_openai);

  const fs::path settings_path = config_dir / "provider-settings.json";
  CHECK(fs::exists(settings_path));
  const fs::path config_path = ws.data_dir / "config.json";
  CHECK(fs::exists(config_path));
  std::ifstream in(config_path, std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  const json config = json::parse(buffer.str(), nullptr, false);
  CHECK(config.is_object());
  CHECK_EQ(config.at("provider").value("kind", std::string()),
           std::string("anthropic"));
  CHECK_EQ(config.at("provider").value("baseUrl", std::string()),
           std::string("https://settings.example/v1"));
  CHECK_EQ(config.value("model", std::string()), std::string("settings-model"));
}

void test_provider_list_collision() {
  Workspace ws = make_workspace("provider-collision");
  const fs::path config_dir = ws.root / "config";
  std::error_code code;
  fs::create_directories(config_dir / "catalog", code);
  {
    std::ofstream out(config_dir / "catalog" / "fixture.json",
                      std::ios::binary | std::ios::trunc);
    out << json({{"schema_version", 1},
                 {"providers",
                  json::array(
                      {{{"id", "opencode"},
                        {"name", "Catalog opencode"},
                        {"endpoints", {{"openai", "https://collide.example/v1"}}},
                        {"models", json::array({{{"id", "collide-1"}}})}}})}})
               .dump(2)
        << "\n";
  }

  rpc::CatalogRpcOptions options;
  options.config_dir = config_dir;
  options.data_dir = ws.data_dir;
  options.keys.read =
      [](std::string_view provider_id) -> std::optional<std::string> {
    if (provider_id == "opencode") return std::string("catalog-secret");
    return std::nullopt;
  };
  options.resolve_secret = [](std::string_view spec)
      -> std::optional<std::string> {
    if (spec == "opencode:opencode") return std::string("opencode-secret");
    return std::nullopt;
  };
  rpc::CatalogRpcService service(std::move(options));

  const json listed = service.provider_list(json::object());
  CHECK(listed.value("ok", false));
  CHECK_EQ(listed.at("providers").size(), std::size_t{5});
  bool saw_builtin = false;
  bool saw_imported = false;
  for (const auto& entry : listed.at("providers")) {
    if (entry.value("id", std::string()) == "opencode") {
      saw_builtin = entry.value("origin", std::string()) == "builtin";
    }
    if (entry.contains("catalogId") && entry.at("catalogId").is_string() &&
        entry.at("catalogId").get<std::string>() == "opencode") {
      saw_imported =
          entry.value("id", std::string()) == "opencode~fixture" &&
          entry.value("origin", std::string()) == "catalog:fixture";
    }
  }
  CHECK(saw_builtin);
  CHECK(saw_imported);

  // The suffixed id resolves back to the catalog provider; the plain id stays
  // built-in.
  CHECK(!service.resolve_provider({{"providerId", "opencode"}})
             .value("ok", true));
  const json resolved =
      service.resolve_provider({{"providerId", "opencode~fixture"}});
  CHECK(resolved.value("ok", false));
  CHECK_EQ(resolved.value("providerId", std::string()), std::string("opencode"));
}

void test_agent_prompt_catalog_provider() {
  Workspace ws = make_workspace("agent-catalog-provider");
  const fs::path config_dir = ws.root / "config";
  std::error_code code;
  fs::create_directories(config_dir / "catalog", code);
  {
    std::ofstream out(config_dir / "catalog" / "fixture.json",
                      std::ios::binary | std::ios::trunc);
    out << json(
               {{"schema_version", 1},
                {"providers",
                 json::array(
                     {{{"id", "alpha"},
                       {"name", "Alpha"},
                       {"endpoints", {{"openai", "https://alpha.example/v1"}}},
                       {"models", json::array({{{"id", "alpha-1"}}})}},
                      {{"id", "beta"},
                       {"name", "Beta"},
                       {"endpoints", {{"anthropic", "https://beta.example"}}},
                       {"auth", {{"anonymous", true}}},
                       {"models", json::array({{{"id", "beta-1"}}})}}})}})
               .dump(2)
        << "\n";
  }

  // Point the real key store at a temp home so `key:alpha` resolves without
  // touching the user's private folder.
  const fs::path home = ws.root / "home";
  fs::create_directories(home / ".kantoku" / "private", code);
  {
    std::ofstream out(home / ".kantoku" / "private" / "api_keys.json",
                      std::ios::binary | std::ios::trunc);
    out << json({{"schema_version", 1},
                 {"keys", {{"alpha", "catalog-secret"}}}})
               .dump(2)
        << "\n";
  }
  EnvRestore profile_guard("USERPROFILE");
  EnvRestore home_guard("HOME");
  set_env_value("USERPROFILE", kantoku::platform::path_to_utf8(home));
  set_env_value("HOME", kantoku::platform::path_to_utf8(home));

  ScriptedProbeHttp http;
  http.replies = {
      {200, "data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\ndata: [DONE]\n\n", ""},
      {200,
       "event: content_block_delta\ndata: {\"type\":\"content_block_delta\","
       "\"delta\":{\"type\":\"text_delta\",\"text\":\"hi\"}}\n\n"
       "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
       ""},
  };

  rpc::RpcDispatcherOptions options = dispatcher_options(ws);
  options.catalog_config_dir = config_dir;
  options.catalog_resolve_secret = [](std::string_view)
      -> std::optional<std::string> { return std::nullopt; };
  rpc::RpcDispatcher dispatcher(options);
  RpcClient client(dispatcher);

  const json created =
      result_of(client.call("session.create", {{"purpose", "provider run"}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());

  rpc::SessionAgentServiceOptions agent_options;
  agent_options.data_dir = ws.data_dir;
  agent_options.workspace = ws.workspace;
  agent_options.http = &http;
  agent_options.config = agent::default_agent_config(ws.data_dir);
  agent_options.config.provider.model = "mock-model";
  rpc::SessionAgentService service(std::move(agent_options));
  dispatcher.set_agent_service(&service);

  const json response = result_of(client.call(
      "agent.prompt", {{"sessionId", session_id},
                       {"prompt", "hello"},
                       {"provider", "alpha"},
                       {"model", "alpha-1"}}));
  CHECK(response.value("status", std::string()) == "completed");
  CHECK(!http.requests.empty());
  if (!http.requests.empty()) {
    CHECK_EQ(http.requests.at(0).url,
             std::string("https://alpha.example/v1/chat/completions"));
    bool saw_auth = false;
    for (const auto& [name, value] : http.requests.at(0).headers) {
      if (name == "Authorization" && value == "Bearer catalog-secret") {
        saw_auth = true;
      }
    }
    CHECK(saw_auth);
  }

  // Anonymous Anthropic-compatible provider: the messages endpoint is used
  // and no key is invented.
  const json beta_response = result_of(client.call(
      "agent.prompt", {{"sessionId", session_id},
                       {"prompt", "hello again"},
                       {"provider", "beta"},
                       {"model", "beta-1"}}));
  CHECK(beta_response.value("status", std::string()) == "completed");
  CHECK(http.requests.size() >= 2);
  if (http.requests.size() >= 2) {
    CHECK_EQ(http.requests.at(1).url, std::string("https://beta.example/messages"));
    bool saw_auth = false;
    for (const auto& [name, value] : http.requests.at(1).headers) {
      (void)value;
      if (name == "Authorization" || name == "x-api-key") {
        saw_auth = true;
      }
    }
    CHECK(!saw_auth);
  }
  dispatcher.set_agent_service(nullptr);
}

void test_event_pump() {
  Workspace ws = make_workspace("events");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  std::vector<json> events;
  dispatcher.set_event_sink(
      [&](const json& event) { events.push_back(event); });

  FakeEventSource source;
  kantoku::supervisor::SupervisorEvent event;
  event.kind = kantoku::supervisor::SupervisorEventKind::JobSucceeded;
  event.id = "evt-1";
  event.task_id = "T-1";
  event.job_id = "J-1";
  event.detail = "worker finished";
  source.events.push_back(event);

  CHECK(dispatcher.pump_events(source) == 1);
  CHECK(events.size() == 1);
  const auto& params = events.front().at("params");
  CHECK(params.value("type", std::string()) == "supervisor.job_succeeded");
  CHECK(params.value("taskId", std::string()) == "T-1");
  CHECK(dispatcher.pump_events(source) == 0);
}

void test_full_jsonl_run() {
  Workspace ws = make_workspace("stream");
  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));

  std::istringstream input(
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.ping\",\"params\":{}}\n"
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session.create\","
      "\"params\":{\"purpose\":\"streamed session\"}}\n"
      "{\"jsonrpc\":\"2.0\",\"method\":\"rpc.ping\",\"params\":{}}\n"
      "not json at all\n"
      "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"nope\"}\n"
      "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"rpc.shutdown\"}\n"
      "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"rpc.ping\"}\n");
  std::ostringstream output;
  rpc::RpcLineServer server(dispatcher, input, output);
  CHECK(server.run() == 0);

  std::vector<json> messages;
  std::istringstream lines(output.str());
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty()) {
      messages.push_back(json::parse(line, nullptr, false));
    }
  }

  int responses = 0;
  int events = 0;
  bool saw_create = false;
  bool saw_unknown = false;
  bool saw_parse_error = false;
  bool saw_shutdown = false;
  int last_ping_id = 0;
  for (const auto& message : messages) {
    if (message.value("method", std::string()) == "event") {
      ++events;
      const auto& params = message.at("params");
      if (params.value("type", std::string()) == "session.created") {
        saw_create = true;
      }
      continue;
    }
    if (!message.contains("id")) {
      continue;
    }
    ++responses;
    const int id = message.at("id").is_number()
                       ? message.at("id").get<int>()
                       : 0;
    if (id == 1) {
      last_ping_id = id;
    }
    if (id == 3) {
      saw_unknown = error_code(message) == -32601;
    }
    if (id == 4) {
      saw_shutdown = message.contains("result");
    }
    if (id == 5) {
      last_ping_id = id;
    }
    if (id == 0) {
      saw_parse_error = error_code(message) == -32700;
    }
  }
  CHECK(saw_create);
  CHECK(saw_unknown);
  CHECK(saw_parse_error);
  CHECK(saw_shutdown);
  // The ping after shutdown is never processed.
  CHECK(last_ping_id == 1);
  // ping, create, parse error, unknown method, shutdown.
  CHECK(responses == 5);
  CHECK(events >= 2);  // session.created + server.shutdown
}

void test_agent_concurrent_sessions() {
  Workspace ws = make_workspace("agent_concurrent");
  const auto session_a =
      kantoku::session::Session::create_in(ws.data_dir, "Session A");
  const auto session_b =
      kantoku::session::Session::create_in(ws.data_dir, "Session B");
  const std::string id_a = session_a.header().id;
  const std::string id_b = session_b.header().id;
  CHECK(!id_a.empty());
  CHECK(!id_b.empty());

  auto provider = std::make_shared<ConcurrentGateProvider>();
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider = provider;
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  rpc::SessionAgentService service(std::move(options));

  struct Outcome {
    json response;
    std::string error;
  };
  Outcome out_a;
  Outcome out_b;
  rpc::AgentPromptRequest req_a;
  req_a.session_id = id_a;
  req_a.prompt = "work on A";
  rpc::AgentPromptRequest req_b;
  req_b.session_id = id_b;
  req_b.prompt = "work on B";

  std::thread thread_a([&] {
    out_a.response = service.prompt(req_a, {}, &out_a.error);
  });
  std::thread thread_b([&] {
    out_b.response = service.prompt(req_b, {}, &out_b.error);
  });

  CHECK(provider->wait_for_entered(2));
  const json active_status = service.status();
  CHECK(active_status.value("running", false));
  const json active_runs = active_status.value("activeRuns", json::array());
  CHECK(active_runs.is_array());
  CHECK_EQ(active_runs.size(), std::size_t(2));
  bool saw_a = false;
  bool saw_b = false;
  for (const auto& run : active_runs) {
    const std::string sid = run.value("sessionId", std::string());
    if (sid == id_a) saw_a = true;
    if (sid == id_b) saw_b = true;
    CHECK(!run.value("runId", std::string()).empty());
  }
  CHECK(saw_a);
  CHECK(saw_b);

  // A second prompt for a session that is already running is still rejected.
  rpc::AgentPromptRequest duplicate = req_a;
  duplicate.prompt = "parallel duplicate on A";
  std::string duplicate_error;
  const json duplicate_result =
      service.prompt(duplicate, {}, &duplicate_error);
  CHECK(duplicate_result.is_null());
  CHECK(duplicate_error.find("already has an active agent run") !=
        std::string::npos);

  // Steering targets the run of the requested session; unknown sessions fail.
  std::string steer_error;
  CHECK(!service.steer("sess_does_not_exist", "nope", &steer_error));
  CHECK(!steer_error.empty());

  provider->release();
  thread_a.join();
  thread_b.join();

  CHECK(out_a.error.empty());
  CHECK(out_b.error.empty());
  CHECK(out_a.response.is_object());
  CHECK(out_b.response.is_object());
  CHECK(out_a.response.value("status", std::string()) == "completed");
  CHECK(out_b.response.value("status", std::string()) == "completed");
  CHECK(out_a.response.value("text", std::string()) == "reply:" + id_a);
  CHECK(out_b.response.value("text", std::string()) == "reply:" + id_b);
  CHECK_EQ(provider->max_active(), 2);

  const json finished_status = service.status();
  CHECK(!finished_status.value("running", true));
  CHECK(finished_status.at("activeRuns").empty());

  const auto saved_a = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, id_a));
  const auto saved_b = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, id_b));
  CHECK(saved_a.has_value());
  CHECK(saved_b.has_value());
  const auto has_reply = [](const kantoku::session::Session& saved,
                            const std::string& reply) {
    for (const auto& entry : saved.entries()) {
      if (entry.value.value("type", std::string()) != "message") continue;
      if (entry.value.value("role", std::string()) != "assistant") continue;
      const auto& content = entry.value.at("content");
      if (content.is_string() && content.get<std::string>() == reply) {
        return true;
      }
    }
    return false;
  };
  if (saved_a.has_value()) {
    CHECK(has_reply(*saved_a, "reply:" + id_a));
  }
  if (saved_b.has_value()) {
    CHECK(has_reply(*saved_b, "reply:" + id_b));
  }
}

kantoku::exec::ProcessResult run_test_git(
    const fs::path& cwd, const std::vector<std::string>& args) {
  auto runner = kantoku::exec::make_process_runner();
  kantoku::exec::ProcessRequest request;
  request.argv.push_back("git");
  request.argv.push_back("-C");
  request.argv.push_back(kantoku::platform::path_to_utf8(cwd));
  for (const auto& arg : args) {
    request.argv.push_back(arg);
  }
  request.timeout_ms = 30000;
  request.create_no_window = true;
  return runner->run(request);
}

bool run_test_git_ok(const fs::path& cwd,
                     const std::vector<std::string>& args) {
  const auto result = run_test_git(cwd, args);
  if (!result.ok()) {
    std::cerr << "git failed: " << result.std_err << result.error << "\n";
  }
  return result.ok();
}

std::string test_git_output(const fs::path& cwd,
                            const std::vector<std::string>& args) {
  auto result = run_test_git(cwd, args);
  if (!result.ok()) {
    return {};
  }
  std::string out = result.std_out;
  while (!out.empty() &&
         (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
    out.pop_back();
  }
  return out;
}

void test_worktree_rpc() {
  Workspace ws = make_workspace("worktree");
  CHECK(run_test_git_ok(ws.workspace, {"init"}));
  CHECK(run_test_git_ok(ws.workspace,
                        {"config", "user.email", "test@example.com"}));
  CHECK(run_test_git_ok(ws.workspace, {"config", "user.name", "Test"}));
  {
    std::ofstream ignore(ws.workspace / ".gitignore", std::ios::binary);
    ignore << ".kantoku/\n.worktrees/\n";
    std::ofstream readme(ws.workspace / "README.md", std::ios::binary);
    readme << "initial\n";
  }
  CHECK(run_test_git_ok(ws.workspace, {"add", "."}));
  CHECK(run_test_git_ok(ws.workspace, {"commit", "-m", "initial"}));
  const std::string initial_branch =
      test_git_output(ws.workspace, {"rev-parse", "--abbrev-ref", "HEAD"});
  CHECK(!initial_branch.empty());

  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  const json detect = result_of(client.call(
      "worktree.detect",
      {{"path", kantoku::platform::path_to_utf8(ws.workspace)}}));
  CHECK(detect.value("isRepository", false));
  CHECK(!detect.value("repoRoot", std::string()).empty());
  CHECK_EQ(detect.value("baseBranch", std::string()), initial_branch);

  // Create a session with a worktree and verify the full data model.
  const json created = result_of(client.call(
      "session.create",
      {{"purpose", "worktree session"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true}}));
  const std::string session_id = created.value("sessionId", std::string());
  CHECK(!session_id.empty());
  const json worktree = created.at("data").at("worktree");
  CHECK_EQ(worktree.value("session_id", std::string()), session_id);
  CHECK_EQ(worktree.value("mode", std::string()), std::string("worktree"));
  CHECK_EQ(worktree.value("branch_name", std::string()),
           std::string("wt/") + session_id);
  CHECK_EQ(worktree.value("base_branch", std::string()), initial_branch);
  CHECK_EQ(worktree.value("status", std::string()), std::string("active"));
  CHECK(!worktree.value("created_at", std::string()).empty());
  const std::string worktree_path =
      worktree.value("worktree_path", std::string());
  const std::string repo_root = worktree.value("repo_root", std::string());
  CHECK(!worktree_path.empty());
  CHECK_EQ(worktree.value("active_cwd", std::string()), worktree_path);
  CHECK_EQ(worktree.value("session_id", std::string()), session_id);
  CHECK(fs::is_directory(kantoku::platform::path_from_utf8(worktree_path)));
  CHECK_EQ(fs::weakly_canonical(
               kantoku::platform::path_from_utf8(repo_root)),
           fs::weakly_canonical(ws.workspace));
  CHECK_EQ(test_git_output(kantoku::platform::path_from_utf8(worktree_path),
                           {"rev-parse", "--abbrev-ref", "HEAD"}),
           std::string("wt/") + session_id);
  // The parent checkout stays clean because .worktrees/ is in info/exclude.
  CHECK(test_git_output(ws.workspace, {"status", "--porcelain"}).empty());

  const json fetched =
      result_of(client.call("session.get", {{"sessionId", session_id}}));
  CHECK_EQ(fetched.at("session").value("cwd", std::string()), worktree_path);
  CHECK_EQ(fetched.at("session").at("worktree").value("session_id", std::string()),
           session_id);
  CHECK_EQ(fetched.at("worktree").value("branch_name", std::string()),
           std::string("wt/") + session_id);

  json status =
      result_of(client.call("worktree.status", {{"sessionId", session_id}}));
  CHECK(status.value("ok", false));
  CHECK_EQ(status.value("active", false), true);
  CHECK_EQ(status.value("dirty", true), false);
  CHECK_EQ(status.value("changedFiles", -1), 0);
  {
    std::ofstream file(kantoku::platform::path_from_utf8(worktree_path) /
                           "feature.txt",
                       std::ios::binary);
    file << "work\n";
  }
  status =
      result_of(client.call("worktree.status", {{"sessionId", session_id}}));
  CHECK_EQ(status.value("dirty", false), true);
  CHECK(status.value("changedFiles", 0) >= 1);

  // Mid-session detach with keep: auto-commits dirty changes, removes the
  // worktree, keeps the branch, and resets cwd/mode in the session data.
  const json detached = result_of(client.call(
      "worktree.detach",
      {{"sessionId", session_id}, {"strategy", "keep"}}));
  CHECK_EQ(detached.value("mode", std::string()), std::string("standard"));
  CHECK_EQ(detached.value("branchDeleted", true), false);
  CHECK_EQ(detached.value("autoCommitted", false), true);
  CHECK_EQ(detached.value("cwd", std::string()), repo_root);
  CHECK(!fs::exists(kantoku::platform::path_from_utf8(worktree_path)));
  CHECK(!test_git_output(ws.workspace,
                         {"rev-parse", "--verify",
                          "refs/heads/wt/" + session_id})
             .empty());
  const json fetched_standard =
      result_of(client.call("session.get", {{"sessionId", session_id}}));
  CHECK_EQ(fetched_standard.at("session").value("cwd", std::string()),
           repo_root);
  CHECK_EQ(fetched_standard.at("session").at("worktree").value("mode", std::string()),
           std::string("standard"));
  CHECK(fetched_standard.at("session").at("worktree").at("worktree_path").is_null());

  // Mid-session attach again: branch exists, so a unique branch name is
  // generated; then detach with discard removes both worktree and branch.
  const json reattached =
      result_of(client.call("worktree.attach", {{"sessionId", session_id}}));
  CHECK_EQ(reattached.value("mode", std::string()), std::string("worktree"));
  const std::string second_branch =
      reattached.at("worktree").value("branch_name", std::string());
  CHECK(!second_branch.empty());
  CHECK(second_branch != "wt/" + session_id);
  CHECK(fs::is_directory(kantoku::platform::path_from_utf8(
      reattached.at("worktree").value("worktree_path", std::string()))));
  const json discarded = result_of(client.call(
      "worktree.detach",
      {{"sessionId", session_id}, {"strategy", "discard"}}));
  CHECK_EQ(discarded.value("branchDeleted", false), true);
  CHECK(test_git_output(ws.workspace,
                        {"rev-parse", "--verify",
                         "refs/heads/" + second_branch})
            .empty());

  // Mid-session attach from a standard session carries dirty parent changes
  // via stash into the new worktree and leaves the parent clean.
  const json plain_created = result_of(client.call(
      "session.create",
      {{"purpose", "plain session"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)}}));
  const std::string plain_id =
      plain_created.value("sessionId", std::string());
  CHECK(!plain_id.empty());
  {
    std::ofstream dirty(ws.workspace / "dirty.txt", std::ios::binary);
    dirty << "dirty work\n";
  }
  const json attached =
      result_of(client.call("worktree.attach", {{"sessionId", plain_id}}));
  CHECK_EQ(attached.value("mode", std::string()), std::string("worktree"));
  const std::string carried_path =
      attached.at("worktree").value("worktree_path", std::string());
  CHECK(fs::exists(kantoku::platform::path_from_utf8(carried_path) /
                   "dirty.txt"));
  CHECK(fs::exists(kantoku::platform::path_from_utf8(carried_path) /
                   "dirty.txt"));
  CHECK(test_git_output(ws.workspace, {"status", "--porcelain"}).empty());
  result_of(client.call(
      "worktree.detach",
      {{"sessionId", plain_id}, {"strategy", "discard"}}));

  // Merge strategy: dirty worktree changes are auto-committed and merged back.
  const json merge_created = result_of(client.call(
      "session.create",
      {{"purpose", "merge session"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true}}));
  const std::string merge_id = merge_created.value("sessionId", std::string());
  const std::string merge_path =
      merge_created.at("data").at("worktree").value("worktree_path", std::string());
  {
    std::ofstream out(kantoku::platform::path_from_utf8(merge_path) /
                          "merged.txt",
                      std::ios::binary);
    out << "merged\n";
  }
  const json merged = result_of(client.call(
      "worktree.detach",
      {{"sessionId", merge_id}, {"strategy", "merge"}}));
  CHECK_EQ(merged.value("autoCommitted", false), true);
  CHECK_EQ(merged.value("branchDeleted", false), true);
  CHECK(fs::exists(ws.workspace / "merged.txt"));
  CHECK(!fs::exists(kantoku::platform::path_from_utf8(merge_path)));

  // Transfer strategy: uncommitted and new files are applied to the parent's
  // working tree.
  const json transfer_created = result_of(client.call(
      "session.create",
      {{"purpose", "transfer session"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true}}));
  const std::string transfer_id =
      transfer_created.value("sessionId", std::string());
  const std::string transfer_path = transfer_created.at("data")
                                        .at("worktree")
                                        .value("worktree_path", std::string());
  {
    std::ofstream out(kantoku::platform::path_from_utf8(transfer_path) /
                          "transferred.txt",
                      std::ios::binary);
    out << "carry me\n";
  }
  const json transferred = result_of(client.call(
      "worktree.detach",
      {{"sessionId", transfer_id}, {"strategy", "transfer"}}));
  CHECK_EQ(transferred.value("branchDeleted", false), true);
  CHECK(fs::exists(ws.workspace / "transferred.txt"));
  CHECK(!fs::exists(kantoku::platform::path_from_utf8(transfer_path)));

  // Session-end close: discard removes the worktree and branch, updates status.
  const json close_created = result_of(client.call(
      "session.create",
      {{"purpose", "close session"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true}}));
  const std::string close_id = close_created.value("sessionId", std::string());
  const std::string close_path =
      close_created.at("data").at("worktree").value("worktree_path", std::string());
  {
    std::ofstream out(kantoku::platform::path_from_utf8(close_path) /
                          "closed.txt",
                      std::ios::binary);
    out << "discard\n";
  }
  const json closed = result_of(client.call(
      "worktree.close",
      {{"sessionId", close_id}, {"action", "discard"}}));
  CHECK_EQ(closed.value("closed", false), true);
  CHECK_EQ(closed.value("branchDeleted", false), true);
  CHECK(!fs::exists(kantoku::platform::path_from_utf8(close_path)));
  const json close_fetched =
      result_of(client.call("session.get", {{"sessionId", close_id}}));
  CHECK_EQ(close_fetched.at("session").at("worktree").value("status", std::string()),
           std::string("closed"));

  // Orphan worktrees listed by git are reported and pruned.
  CHECK(run_test_git_ok(
      ws.workspace,
      {"worktree", "add", "-b", "wt/orphan",
       kantoku::platform::path_to_utf8(ws.workspace / ".worktrees" / "orphan"),
       "HEAD"}));
  const json orphans = result_of(client.call("worktree.orphans"));
  const fs::path expected_orphan =
      fs::weakly_canonical(ws.workspace / ".worktrees" / "orphan");
  bool saw_orphan = false;
  for (const auto& item : orphans.at("orphans")) {
    const fs::path actual = fs::weakly_canonical(
        kantoku::platform::path_from_utf8(
            item.value("worktree_path", std::string())));
    if (actual == expected_orphan) {
      saw_orphan = true;
    }
  }
  CHECK(saw_orphan);
  const json pruned =
      result_of(client.call("worktree.prune", {{"orphans", orphans.at("orphans")}}));
  CHECK(pruned.value("pruned", 0) >= 1);
  CHECK(!fs::exists(ws.workspace / ".worktrees" / "orphan"));

  // Non-git folders fall back to a normal session without failing creation.
  // Use the OS temp directory (outside this source checkout) so rev-parse
  // cannot see an enclosing repository.
  Workspace plain_ws;
  plain_ws.root =
      fs::temp_directory_path() /
      ("kantoku-worktree-nogit-" + std::to_string(++g_counter));
  plain_ws.workspace = plain_ws.root / "workspace";
  plain_ws.data_dir = plain_ws.workspace / ".kantoku";
  fs::remove_all(plain_ws.root);
  fs::create_directories(plain_ws.data_dir);
  rpc::RpcDispatcher plain_dispatcher(dispatcher_options(plain_ws));
  RpcClient plain_client(plain_dispatcher);
  const json plain = result_of(plain_client.call(
      "session.create",
      {{"purpose", "no repo"},
       {"cwd", kantoku::platform::path_to_utf8(plain_ws.workspace)},
       {"useWorktree", true}}));
  CHECK(plain.at("data").at("worktree").is_null());
  CHECK(plain.at("data").contains("worktreeSkipped"));
}

void test_worktree_review_fixes_rpc() {
  Workspace ws = make_workspace("worktree_review_fixes");
  CHECK(run_test_git_ok(ws.workspace, {"init"}));
  CHECK(run_test_git_ok(ws.workspace,
                        {"config", "user.email", "test@example.com"}));
  CHECK(run_test_git_ok(ws.workspace, {"config", "user.name", "Test"}));
  {
    std::ofstream ignore(ws.workspace / ".gitignore", std::ios::binary);
    ignore << ".kantoku/\n.worktrees/\n";
    std::ofstream readme(ws.workspace / "README.md", std::ios::binary);
    readme << "detached base\n";
  }
  CHECK(run_test_git_ok(ws.workspace, {"add", "."}));
  CHECK(run_test_git_ok(ws.workspace, {"commit", "-m", "initial"}));
  const std::string base_sha =
      test_git_output(ws.workspace, {"rev-parse", "HEAD"});
  CHECK(!base_sha.empty());
  CHECK(run_test_git_ok(ws.workspace, {"checkout", "--detach", "HEAD"}));

  auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  RpcClient client(dispatcher);

  const json detect = result_of(client.call(
      "worktree.detect",
      {{"path", kantoku::platform::path_to_utf8(ws.workspace)}}));
  CHECK(detect.value("isRepository", false));
  CHECK_EQ(detect.value("baseBranch", std::string()), base_sha);

  // Invalid port definitions are rejected before any worktree is created.
  const auto worktree_count = [&]() {
    const std::string listed =
        test_git_output(ws.workspace, {"worktree", "list", "--porcelain"});
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = listed.find("worktree ", pos)) != std::string::npos) {
      ++count;
      pos += 9;
    }
    return count;
  };
  const std::size_t before_invalid = worktree_count();
  const json invalid_ports = client.call(
      "session.create",
      {{"purpose", "invalid ports"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true},
       {"ports", {{"in", "not-an-array"}}}});
  CHECK(error_code(invalid_ports) != 0);
  CHECK_EQ(worktree_count(), before_invalid);

  // Transfer from a detached-HEAD base must include committed worktree
  // changes, not just uncommitted ones.
  const json created = result_of(client.call(
      "session.create",
      {{"purpose", "detached transfer"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true}}));
  const std::string session_id = created.value("sessionId", std::string());
  const json worktree = created.at("data").at("worktree");
  CHECK_EQ(worktree.value("base_branch", std::string()), base_sha);
  const fs::path wt_path = kantoku::platform::path_from_utf8(
      worktree.value("worktree_path", std::string()));
  {
    std::ofstream out(wt_path / "committed.txt", std::ios::binary);
    out << "committed in worktree\n";
  }
  CHECK(run_test_git_ok(wt_path, {"add", "committed.txt"}));
  CHECK(run_test_git_ok(wt_path, {"commit", "-m", "worktree commit"}));
  const json transferred = result_of(client.call(
      "worktree.detach",
      {{"sessionId", session_id}, {"strategy", "transfer"}}));
  CHECK_EQ(transferred.value("branchDeleted", false), true);
  CHECK(fs::exists(ws.workspace / "committed.txt"));
  CHECK(!fs::exists(wt_path));
  fs::remove(ws.workspace / "committed.txt");

  // Merge strategy also accepts a parent repository detached at the stored
  // base commit.
  const json merge_created = result_of(client.call(
      "session.create",
      {{"purpose", "detached merge"},
       {"cwd", kantoku::platform::path_to_utf8(ws.workspace)},
       {"useWorktree", true}}));
  const std::string merge_id =
      merge_created.value("sessionId", std::string());
  const fs::path merge_wt = kantoku::platform::path_from_utf8(
      merge_created.at("data").at("worktree").value("worktree_path", std::string()));
  {
    std::ofstream out(merge_wt / "merged-detached.txt", std::ios::binary);
    out << "merged detached\n";
  }
  const json merged = result_of(client.call(
      "worktree.detach",
      {{"sessionId", merge_id}, {"strategy", "merge"}}));
  CHECK_EQ(merged.value("autoCommitted", false), true);
  CHECK_EQ(merged.value("branchDeleted", false), true);
  CHECK(fs::exists(ws.workspace / "merged-detached.txt"));

  // Client-supplied orphan paths outside <repo>/.worktrees are rejected.
  const fs::path victim = ws.workspace / "victim";
  fs::create_directories(victim);
  const json rejected = client.call(
      "worktree.prune",
      {{"orphans",
        json::array({{{"repo_root",
                       kantoku::platform::path_to_utf8(ws.workspace)},
                      {"worktree_path",
                       kantoku::platform::path_to_utf8(victim)},
                      {"branch_name", "wt/evil"}}})}});
  CHECK(error_code(rejected) != 0);
  CHECK(fs::is_directory(victim));
}


void test_agent_background_run() {
  Workspace ws = make_workspace("agent_background");
  const auto session =
      kantoku::session::Session::create_in(ws.data_dir, "Background session");
  const std::string session_id = session.header().id;
  CHECK(!session_id.empty());

  auto provider = std::make_shared<ConcurrentGateProvider>();
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider = provider;
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  rpc::SessionAgentService service(std::move(options));

  std::mutex events_mutex;
  std::vector<std::pair<std::string, json>> events;
  const auto sink = [&](const std::string& type, json params) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.emplace_back(type, std::move(params));
  };
  const auto has_event = [&](const std::string& type) {
    std::lock_guard<std::mutex> lock(events_mutex);
    for (const auto& item : events) {
      if (item.first == type) return true;
    }
    return false;
  };
  const auto background_event = [&]() -> json {
    std::lock_guard<std::mutex> lock(events_mutex);
    for (const auto& item : events) {
      if (item.first == "agent.background_done") return item.second;
    }
    return json();
  };
  const auto wait_until = [](auto predicate) {
    for (int i = 0; i < 500; ++i) {
      if (predicate()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
  };

  rpc::AgentPromptRequest first;
  first.session_id = session_id;
  first.prompt = "long foreground task";
  json first_response;
  std::string first_error;
  std::thread first_thread([&] {
    first_response = service.prompt(first, sink, &first_error);
  });
  CHECK(wait_until([&] { return provider->active_count() >= 1; }));

  std::string background_error;
  const json background = service.background(session_id, &background_error);
  CHECK(background.is_object());
  CHECK(background_error.empty());
  CHECK_EQ(background.value("status", std::string()),
           std::string("backgrounded"));
  const std::string background_id =
      background.value("backgroundId", std::string());
  CHECK(!background_id.empty());

  first_thread.join();
  CHECK(first_error.empty());
  CHECK(first_response.is_object());
  CHECK_EQ(first_response.value("status", std::string()),
           std::string("backgrounded"));
  CHECK_EQ(first_response.value("backgroundId", std::string()), background_id);

  const json after_background = service.status();
  CHECK(after_background.at("activeRuns").empty());
  CHECK(after_background.value("backgroundRuns", json::array()).size() ==
        std::size_t(1));

  // The session is immediately usable: a second prompt can run while the
  // backgrounded provider call is still blocked.
  rpc::AgentPromptRequest second;
  second.session_id = session_id;
  second.prompt = "new foreground task";
  json second_response;
  std::string second_error;
  std::thread second_thread([&] {
    second_response = service.prompt(second, sink, &second_error);
  });
  CHECK(wait_until([&] { return provider->active_count() >= 2; }));
  const json concurrent_status = service.status();
  CHECK_EQ(concurrent_status.at("activeRuns").size(), std::size_t(1));
  CHECK_EQ(concurrent_status.at("activeRuns").at(0).value(
               "sessionId", std::string()),
           session_id);
  CHECK_EQ(provider->max_active(), 2);

  provider->release();
  second_thread.join();
  CHECK(second_error.empty());
  CHECK(second_response.is_object());
  CHECK_EQ(second_response.value("status", std::string()),
           std::string("completed"));

  CHECK(wait_until([&] {
    return has_event("agent.background_done") &&
           service.status().at("backgroundRuns").empty();
  }));
  const json done = background_event();
  CHECK_EQ(done.value("backgroundId", std::string()), background_id);
  CHECK_EQ(done.value("sessionId", std::string()), session_id);
  CHECK_EQ(done.value("status", std::string()), std::string("completed"));
  CHECK(done.value("text", std::string()).rfind("reply:", 0) == 0);

  // The result is persisted as a session_input entry on the parent session.
  const auto saved = kantoku::session::Session::load(
      rpc::find_session_file(ws.data_dir, session_id));
  CHECK(saved.has_value());
  bool saw_background_input = false;
  if (saved.has_value()) {
    for (const auto& entry : saved->entries()) {
      if (entry.type != kantoku::session::EntryType::SessionInput) continue;
      if (entry.value.value("port", std::string()) != "background") continue;
      if (entry.value.value("fromSession", std::string()) !=
          "background:" + background_id) {
        continue;
      }
      const std::string content =
          entry.value.value("content", std::string());
      if (content.find("[BACKGROUND TASK COMPLETED]") != std::string::npos &&
          content.find("reply:") != std::string::npos) {
        saw_background_input = true;
      }
    }
  }
  CHECK(saw_background_input);

  // Backgrounding again when nothing is running is rejected cleanly.
  std::string idle_error;
  CHECK(service.background(session_id, &idle_error).is_null());
  CHECK(!idle_error.empty());

  // The dispatcher exposes the RPC method.
  rpc::RpcDispatcherOptions dispatcher_options_value;
  dispatcher_options_value.workspace = ws.workspace;
  dispatcher_options_value.data_dir = ws.data_dir;
  rpc::RpcDispatcher dispatcher(std::move(dispatcher_options_value));
  const auto methods = dispatcher.method_names();
  CHECK(std::find(methods.begin(), methods.end(), "agent.background") !=
        methods.end());
}

void test_agent_background_clears_followups() {
  Workspace ws = make_workspace("agent_background_followups");
  const auto session =
      kantoku::session::Session::create_in(ws.data_dir, "Background followups");
  const std::string session_id = session.header().id;
  CHECK(!session_id.empty());

  auto provider = std::make_shared<ConcurrentGateProvider>();
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider = provider;
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  rpc::SessionAgentService service(std::move(options));

  std::mutex events_mutex;
  std::vector<std::pair<std::string, json>> events;
  const auto sink = [&](const std::string& type, json params) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.emplace_back(type, std::move(params));
  };
  const auto background_event = [&]() -> json {
    std::lock_guard<std::mutex> lock(events_mutex);
    for (const auto& item : events) {
      if (item.first == "agent.background_done") return item.second;
    }
    return json();
  };
  const auto wait_until = [](auto predicate) {
    for (int i = 0; i < 500; ++i) {
      if (predicate()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
  };

  rpc::AgentPromptRequest request;
  request.session_id = session_id;
  request.prompt = "long foreground task";
  json first_response;
  std::string first_error;
  std::thread first_thread([&] {
    first_response = service.prompt(request, sink, &first_error);
  });
  CHECK(wait_until([&] { return provider->active_count() >= 1; }));

  std::string follow_error;
  int follow_up_id = 0;
  CHECK(service.follow_up(session_id,
                          "queued follow-up that must not run in background",
                          &follow_error, &follow_up_id));
  CHECK(follow_error.empty());
  CHECK(follow_up_id > 0);

  std::string background_error;
  const json background = service.background(session_id, &background_error);
  CHECK(background.is_object());
  CHECK(background_error.empty());
  const std::string background_id =
      background.value("backgroundId", std::string());
  CHECK(!background_id.empty());

  first_thread.join();
  CHECK(first_error.empty());
  CHECK(first_response.is_object());
  CHECK_EQ(first_response.value("status", std::string()),
           std::string("backgrounded"));

  provider->release();
  CHECK(wait_until([&] {
    return service.status().value("backgroundRuns", json::array()).empty();
  }));
  CHECK(wait_until([&] {
    return background_event().is_object();
  }));
  const json done = background_event();
  CHECK(done.is_object());
  if (done.is_object()) {
    CHECK_EQ(done.value("backgroundId", std::string()), background_id);
    // A leftover follow-up would have triggered a second LLM turn.
    CHECK_EQ(done.value("turns", 0), 1);
    CHECK_EQ(done.value("status", std::string()), std::string("completed"));
  }
}

void test_agent_background_result_deferred_until_foreground_done() {
  Workspace ws = make_workspace("agent_background_deferred");
  const auto session =
      kantoku::session::Session::create_in(ws.data_dir, "Background deferred");
  const std::string session_id = session.header().id;
  CHECK(!session_id.empty());
  const auto path = rpc::find_session_file(ws.data_dir, session_id);
  CHECK(!path.empty());

  auto provider = std::make_shared<SelectiveGateProvider>();
  rpc::SessionAgentServiceOptions options;
  options.data_dir = ws.data_dir;
  options.workspace = ws.workspace;
  options.provider = provider;
  options.config = agent::default_agent_config(ws.data_dir);
  options.config.provider.model = "mock-model";
  options.system_prefix = "";
  rpc::SessionAgentService service(std::move(options));

  std::mutex events_mutex;
  std::vector<std::pair<std::string, json>> events;
  const auto sink = [&](const std::string& type, json params) {
    std::lock_guard<std::mutex> lock(events_mutex);
    events.emplace_back(type, std::move(params));
  };
  const auto has_event = [&](const std::string& type) {
    std::lock_guard<std::mutex> lock(events_mutex);
    for (const auto& item : events) {
      if (item.first == type) return true;
    }
    return false;
  };
  const auto find_event = [&](const std::string& type) -> json {
    std::lock_guard<std::mutex> lock(events_mutex);
    for (const auto& item : events) {
      if (item.first == type) return item.second;
    }
    return json();
  };
  const auto wait_until = [](auto predicate) {
    for (int i = 0; i < 500; ++i) {
      if (predicate()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
  };
  const auto has_background_input = [&]() {
    const auto loaded = kantoku::session::Session::load(path);
    if (!loaded.has_value()) return false;
    for (const auto& entry : loaded->entries()) {
      if (entry.type != kantoku::session::EntryType::SessionInput) continue;
      if (entry.value.value("port", std::string()) != "background") continue;
      return true;
    }
    return false;
  };

  rpc::AgentPromptRequest background_request;
  background_request.session_id = session_id;
  background_request.prompt = "background source task";
  json background_response;
  std::string background_error;
  std::thread background_thread([&] {
    background_response =
        service.prompt(background_request, sink, &background_error);
  });
  CHECK(provider->wait_for_entered(1));
  std::string detach_error;
  const json detached = service.background(session_id, &detach_error);
  CHECK(detached.is_object());
  CHECK(detach_error.empty());
  const std::string background_id =
      detached.value("backgroundId", std::string());
  CHECK(!background_id.empty());
  background_thread.join();
  CHECK(background_error.empty());
  CHECK(background_response.is_object());
  CHECK_EQ(background_response.value("status", std::string()),
           std::string("backgrounded"));

  // Start a foreground run on the same session and keep it blocked.
  rpc::AgentPromptRequest foreground_request;
  foreground_request.session_id = session_id;
  foreground_request.prompt = "foreground task";
  json foreground_response;
  std::string foreground_error;
  std::thread foreground_thread([&] {
    foreground_response =
        service.prompt(foreground_request, sink, &foreground_error);
  });
  CHECK(provider->wait_for_entered(2));

  // Finish the background run while the foreground run is still active.
  provider->release_call(1);
  CHECK(wait_until([&] {
    return has_event("agent.background_done") &&
           service.status().value("backgroundRuns", json::array()).empty();
  }));
  const json done = find_event("agent.background_done");
  CHECK(done.is_object());
  if (done.is_object()) {
    CHECK_EQ(done.value("backgroundId", std::string()), background_id);
    CHECK_EQ(done.value("deferred", false), true);
  }
  // The result is queued, not written into the session yet.
  CHECK(!has_background_input());

  provider->release_call(2);
  foreground_thread.join();
  CHECK(foreground_error.empty());
  CHECK(foreground_response.is_object());
  CHECK_EQ(foreground_response.value("status", std::string()),
           std::string("completed"));

  CHECK(wait_until([&] { return has_event("agent.background_delivered"); }));
  const json delivered = find_event("agent.background_delivered");
  CHECK(delivered.is_object());
  if (delivered.is_object()) {
    CHECK_EQ(delivered.value("sessionId", std::string()), session_id);
    const auto ids = delivered.value("backgroundIds", json::array());
    CHECK(ids.is_array());
    bool saw_id = false;
    if (ids.is_array()) {
      for (const auto& id : ids) {
        if (id.is_string() && id.get<std::string>() == background_id) {
          saw_id = true;
        }
      }
    }
    CHECK(saw_id);
  }
  CHECK(has_background_input());
}

class FakePtyHost final : public rpc::IPtyHost {
 public:
  explicit FakePtyHost(int start_delay_ms = 0, bool fail_start = false)
      : start_delay_ms_(start_delay_ms), fail_start_(fail_start) {}

  bool start(const rpc::PtyLaunchOptions& options,
             std::string* error) override {
    if (start_delay_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(start_delay_ms_));
    }
    if (fail_start_) {
      if (error != nullptr) {
        *error = "simulated start failure";
      }
      return false;
    }
    columns_ = options.size.columns;
    rows_ = options.size.rows;
    running_ = true;
    std::lock_guard<std::mutex> lock(mutex_);
    events_.push_back({rpc::PtyEventType::Output, "hello\r\n", -1});
    return true;
  }

  bool write(std::string_view data) override {
    if (!running_) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    events_.push_back({rpc::PtyEventType::Output, std::string(data), -1});
    return true;
  }

  bool resize(rpc::PtySize size) override {
    if (!running_) return false;
    columns_ = size.columns;
    rows_ = size.rows;
    return true;
  }

  bool kill(int exit_code) override {
    running_ = false;
    exit_code_ = exit_code;
    return true;
  }

  bool running() const override { return running_; }
  int exit_code() const override { return exit_code_; }

  std::optional<rpc::PtyEvent> poll(int timeout_ms) override {
    (void)timeout_ms;
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty()) {
      return std::nullopt;
    }
    auto ev = std::move(events_.front());
    events_.pop_front();
    return ev;
  }

  void attach() override { attached_ = true; }
  void detach() override { attached_ = false; }
  bool attached() const override { return attached_; }

  rpc::PtyScreen snapshot() const override {
    rpc::PtyScreen screen;
    screen.columns = columns_;
    screen.rows = rows_;
    return screen;
  }

 private:
  int start_delay_ms_ = 0;
  bool fail_start_ = false;
  std::atomic<bool> running_{false};
  std::atomic<int> exit_code_{-1};
  std::atomic<bool> attached_{false};
  int columns_ = 80;
  int rows_ = 24;
  std::mutex mutex_;
  std::deque<rpc::PtyEvent> events_;
};

void test_pty_spawn_and_tabs_rpc() {
  Workspace ws = make_workspace("pty-tabs");
  auto disp_options = dispatcher_options(ws);
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
  dispatcher.set_pty_host_factory(
      [] { return std::make_unique<FakePtyHost>(60, false); });
  RpcClient client(dispatcher);

  // Concurrent spawn + list while the background poll thread runs every 20ms.
  std::atomic<bool> list_failed{false};
  std::thread lister([&] {
    for (int i = 0; i < 10; ++i) {
      const json resp = dispatcher.handle_line(
          R"({"jsonrpc":"2.0","id":999,"method":"pty.list","params":{}})")
          .value();
      if (resp.contains("error")) {
        list_failed = true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  const json first = result_of(client.call("pty.spawn", {{"cols", 80}, {"rows", 24}}));
  const std::string pty1 = first.at("ptyId").get<std::string>();
  CHECK(!pty1.empty());

  const json second = result_of(client.call("pty.spawn", {{"cols", 80}, {"rows", 24}}));
  const std::string pty2 = second.at("ptyId").get<std::string>();
  CHECK(!pty2.empty());
  CHECK(pty1 != pty2);

  lister.join();
  CHECK(!list_failed.load());

  const json listed = result_of(client.call("pty.list"));
  CHECK(listed.at("available").get<bool>());
  CHECK_EQ(listed.at("ptys").size(), 2u);

  const json attached1 = result_of(client.call("pty.attach", {{"ptyId", pty1}}));
  CHECK(attached1.at("attached").get<bool>());
  result_of(client.call("pty.detach", {{"ptyId", pty1}}));

  const json attached2 = result_of(client.call("pty.attach", {{"ptyId", pty2}}));
  CHECK(attached2.at("attached").get<bool>());

  result_of(client.call("pty.kill", {{"ptyId", pty1}}));
  result_of(client.call("pty.kill", {{"ptyId", pty2}}));
  const json after_kill = result_of(client.call("pty.list"));
  CHECK_EQ(after_kill.at("ptys").size(), 0u);
}

}  // namespace

int main() {
  {
    Workspace ws = make_workspace("basic");
    auto disp_options = dispatcher_options(ws);
  disp_options.catalog_config_dir = ws.root / "config";
  rpc::RpcDispatcher dispatcher(std::move(disp_options));
    RpcClient client(dispatcher);

    test_envelope_and_errors(dispatcher, client);
    test_workspace_and_projects(dispatcher, client, ws);

    test_sessions(dispatcher, client);
    test_session_io_regression(dispatcher, client);

    test_tasks(dispatcher, client);

    const json tasks = result_of(client.call("task.list"));
    const std::string task_id =
        tasks.at("tasks").front().value("id", std::string());
    test_escalation_and_triage(client, task_id);
    test_agent_and_usage(dispatcher, client, ws);
    test_harness_rpc(dispatcher, client);
    test_harness_agent_runs(dispatcher, client, ws);
    test_approvals_and_mcp(dispatcher, client);
  }

  test_full_jsonl_run();
  test_session_read_all_entries();
  test_session_read_summary_matches_full();
  test_session_get_matches_parsed_session();
  test_session_branch_and_fork_rpc();
  test_event_pump();
  test_catalog_rpc();
  test_catalog_onboarding_rpc();
  test_provider_settings_rpc();
  test_secrets_migration_rpc();
  test_provider_list_collision();
  test_agent_prompt_catalog_provider();
  test_agent_concurrent_sessions();
  test_agent_background_run();
  test_agent_background_clears_followups();
  test_agent_background_result_deferred_until_foreground_done();
  test_file_browser_rpc();
  test_session_generate_title_rpc();
  test_session_translate_text_async_rpc();
  test_session_paraphrase_and_proofread_async_rpc();
  test_summarize_drains_pending_background_result();
  test_translation_cancel_on_shutdown();
  test_session_summarize_context_rpc();
  test_worktree_rpc();
  test_worktree_review_fixes_rpc();
  test_topic_shift_rpc();
  test_session_command_run_rpc();
  test_session_command_approval_rpc();
  test_pty_spawn_and_tabs_rpc();

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " RPC test check(s) failed\n";
    return 1;
  }
  std::cout << "All RPC tests passed\n";
  return 0;
}
