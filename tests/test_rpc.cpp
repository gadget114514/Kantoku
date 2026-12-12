#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/agent/agent_loop.h"
#include "core/harness/harness_registry.h"
#include "core/llm/provider.h"
#include "core/rpc/rpc_agent.h"
#include "core/rpc/rpc_dispatcher.h"
#include "core/rpc/rpc_protocol.h"
#include "core/rpc/rpc_server.h"
#include "core/rpc/rpc_util.h"
#include "core/session/session.h"
#include "core/supervisor/runtime.h"
#include "core/tools/tool_registry.h"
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
                 std::string* error) override {
    (void)session_id;
    (void)error;
    last_follow_up = text;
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

  const json status =
      result_of(client.call("session.status", {{"status", "idle"}}));
  CHECK(status.value("status", std::string()) == "idle");
  CHECK(result_of(client.call("session.status", {{"status", "active"}}))
            .value("status", std::string()) == "active");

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
  CHECK(fake.last_follow_up == "then summarize");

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
    CHECK(item.at("permissions").value("exec", std::string()) == "none");
    CHECK(!item.at("tools").at("deny").empty());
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
  // design: no bash (exec none) and no write/edit (empty scoped write set).
  CHECK(has_tool(provider.last_request, "read"));
  CHECK(!has_tool(provider.last_request, "bash"));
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

void test_topic_shift_rpc() {
  Workspace ws = make_workspace("topic");
  rpc::RpcDispatcher dispatcher(dispatcher_options(ws));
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
#endif
}

void test_event_pump() {
  Workspace ws = make_workspace("events");
  rpc::RpcDispatcher dispatcher(dispatcher_options(ws));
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
  rpc::RpcDispatcher dispatcher(dispatcher_options(ws));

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

}  // namespace

int main() {
  {
    Workspace ws = make_workspace("basic");
    rpc::RpcDispatcher dispatcher(dispatcher_options(ws));
    RpcClient client(dispatcher);

    test_envelope_and_errors(dispatcher, client);
    test_workspace_and_projects(dispatcher, client, ws);

    test_sessions(dispatcher, client);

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
  test_event_pump();
  test_catalog_rpc();
  test_topic_shift_rpc();

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " RPC test check(s) failed\n";
    return 1;
  }
  std::cout << "All RPC tests passed\n";
  return 0;
}
