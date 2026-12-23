#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "core/harness/builtin_harnesses.h"
#include "core/harness/resolve.h"
#include "core/session/session.h"
#include "core/supervisor/action_protocol.h"
#include "core/supervisor/boundary_guard.h"
#include "core/supervisor/brief.h"
#include "core/supervisor/concurrency.h"
#include "core/supervisor/policy.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/session_manager.h"
#include "core/supervisor/session_work_backend.h"
#include "core/supervisor/supervisor_llm.h"
#include "core/supervisor/supervisor_loop.h"
#include "core/supervisor/tool_set.h"
#include "core/supervisor/types.h"
#include "core/supervisor/work_backend.h"
#include "core/plugins/plugin_host.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/session_tools.h"
#include "core/tools/supervisor_tools.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using kantoku::platform::Path;
using namespace kantoku::supervisor;
namespace task = kantoku::task;
namespace session = kantoku::session;
namespace harness = kantoku::harness;

int g_temp_counter = 0;

Path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return kantoku::platform::path_from_utf8(KANTOKU_TEST_TEMP_DIR);
#else
  return fs::current_path() / "test-tmp";
#endif
}

Path fresh_root() {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  Path dir = test_root() / "supervisor-tests" /
             (std::to_string(++g_temp_counter) + "-" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  kantoku::platform::ensure_directory(dir);
  return dir;
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

bool session_file_contains(const fs::path& path, const std::string& needle) {
  auto loaded = session::Session::load(path, nullptr);
  if (!loaded.has_value()) {
    return false;
  }
  for (const auto& entry : loaded->entries()) {
    if (entry.value.contains("content") &&
        entry.value.at("content").is_string() &&
        contains(entry.value.at("content").get<std::string>(), needle)) {
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

class FakeRuntime : public ISupervisorRuntime {
 public:
  std::map<std::string, task::Task> tasks;
  std::vector<WorkerJob> job_list;
  std::vector<task::Escalation> escalation_list;
  std::vector<task::TriageCard> triage_list;
  std::vector<std::string>* trace = nullptr;
  int dispatch_calls = 0;
  int retry_calls = 0;
  int next_task = 1;
  int next_job = 1;
  std::string isolation = "host-guarded";

  std::vector<task::Task> list_tasks() const override {
    std::vector<task::Task> result;
    for (const auto& [id, item] : tasks) {
      (void)id;
      result.push_back(item);
    }
    return result;
  }

  std::optional<task::Task> get_task(const std::string& id) const override {
    const auto it = tasks.find(id);
    if (it == tasks.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  task::Task create_task(const std::string& title,
                         const std::vector<std::string>& depends_on,
                         std::string* error) override {
    (void)error;
    task::Task created;
    created.id = "T-" + std::to_string(next_task++);
    created.title = title;
    created.status = task::TaskStatus::Ready;
    created.depends_on = depends_on;
    tasks[created.id] = created;
    if (trace != nullptr) {
      trace->push_back("create");
    }
    return created;
  }

  bool update_task_status(const std::string& id, task::TaskStatus status,
                          std::string* error) override {
    const auto it = tasks.find(id);
    if (it == tasks.end()) {
      if (error != nullptr) {
        *error = "task not found: " + id;
      }
      return false;
    }
    it->second.status = status;
    return true;
  }

  bool retry_task(const std::string& id, std::string* error) override {
    const auto it = tasks.find(id);
    if (it == tasks.end()) {
      if (error != nullptr) {
        *error = "task not found: " + id;
      }
      return false;
    }
    ++retry_calls;
    if (trace != nullptr) {
      trace->push_back("retry");
    }
    it->second.status = task::TaskStatus::Queued;
    WorkerJob job;
    job.id = "J-" + std::to_string(next_job++);
    job.task_id = id;
    job.state = JobState::Queued;
    job_list.push_back(job);
    return true;
  }

  std::vector<WorkerJob> dispatch(const DispatchRequest& request,
                                 std::string* error) override {
    (void)error;
    ++dispatch_calls;
    if (trace != nullptr) {
      trace->push_back("dispatch");
    }
    std::vector<WorkerJob> launched;
    for (const auto& id : request.task_ids) {
      const auto it = tasks.find(id);
      if (it == tasks.end()) {
        continue;
      }
      it->second.status = task::TaskStatus::Running;
      WorkerJob job;
      job.id = "J-" + std::to_string(next_job++);
      job.task_id = id;
      job.state = JobState::Running;
      job.summary = "projected: worker running";
      job.output_ref = "RAW_WORKER_OUTPUT_SHOULD_NOT_LEAK";
      job_list.push_back(job);
      launched.push_back(job);
    }
    return launched;
  }

  std::vector<WorkerJob> jobs() const override { return job_list; }

  std::vector<task::Escalation> escalations() const override {
    return escalation_list;
  }

  std::vector<task::TriageCard> triage_cards() const override {
    return triage_list;
  }

  bool resolve_escalation(const std::string& id, const std::string& answer,
                          const std::string& rationale,
                          std::string* error) override {
    (void)rationale;
    (void)error;
    for (auto& item : escalation_list) {
      if (item.id == id) {
        item.answer = answer;
        item.answered = true;
        item.status = "answered";
        return true;
      }
    }
    return false;
  }

  bool create_escalation(const std::string& task_id,
                         const std::string& question,
                         const std::string& guidance,
                         const std::vector<std::string>& expect,
                         std::string* error) override {
    (void)error;
    task::Escalation escalation;
    escalation.id = "E-" + std::to_string(escalation_list.size() + 1);
    escalation.task_id = task_id;
    escalation.question = question;
    escalation.guidance = guidance;
    escalation.expect = expect;
    escalation_list.push_back(escalation);
    return true;
  }

  bool has_running_jobs() const override {
    for (const auto& job : job_list) {
      if (job.state == JobState::Running || job.state == JobState::Queued) {
        return true;
      }
    }
    return false;
  }

  bool all_tasks_terminal() const override {
    for (const auto& [id, item] : tasks) {
      (void)id;
      if (!task::is_terminal(item.status)) {
        return false;
      }
    }
    return true;
  }

  int open_task_count() const override {
    int count = 0;
    for (const auto& [id, item] : tasks) {
      (void)id;
      if (!task::is_terminal(item.status)) {
        ++count;
      }
    }
    return count;
  }

  std::string isolation_level() const override { return isolation; }

  void fail_task(const std::string& task_id) {
    const auto it = tasks.find(task_id);
    if (it != tasks.end()) {
      it->second.status = task::TaskStatus::Failed;
    }
    for (auto& job : job_list) {
      if (job.task_id == task_id && job.state == JobState::Running) {
        job.state = JobState::Failed;
      }
    }
  }

  void succeed_task(const std::string& task_id) {
    const auto it = tasks.find(task_id);
    if (it != tasks.end()) {
      it->second.status = task::TaskStatus::Done;
    }
    for (auto& job : job_list) {
      if (job.task_id == task_id && job.state != JobState::Succeeded) {
        job.state = JobState::Succeeded;
      }
    }
  }
};

class FakeEventSource : public IEventSource {
 public:
  struct Scheduled {
    int after_wait = 0;
    SupervisorEvent event;
  };

  std::deque<SupervisorEvent> queued;
  std::vector<Scheduled> scheduled;
  std::vector<std::string>* trace = nullptr;
  std::function<void(const SupervisorEvent&)> delivered;
  int wait_calls = 0;
  int timed_waits = 0;

  std::optional<SupervisorEvent> wait_for_event(int timeout_ms) override {
    if (trace != nullptr) {
      trace->push_back("wait");
    }
    ++wait_calls;
    if (timeout_ms > 0) {
      ++timed_waits;
    }
    for (auto it = scheduled.begin(); it != scheduled.end();) {
      if (it->after_wait <= timed_waits) {
        queued.push_back(it->event);
        it = scheduled.erase(it);
      } else {
        ++it;
      }
    }
    if (queued.empty()) {
      return std::nullopt;
    }
    SupervisorEvent event = queued.front();
    queued.pop_front();
    if (delivered) {
      delivered(event);
    }
    return event;
  }

  bool has_pending_events() const override { return !queued.empty(); }

  void schedule(int after_wait, SupervisorEvent event) {
    scheduled.push_back({after_wait, std::move(event)});
  }
};

class FakeLlm : public ISupervisorLlm {
 public:
  std::vector<SupervisorResponse> script;
  std::function<SupervisorResponse(const SupervisorPrompt&, int)> responder;
  std::vector<SupervisorPrompt> prompts;
  std::vector<std::string>* trace = nullptr;
  int calls = 0;

  SupervisorResponse respond(const SupervisorPrompt& prompt) override {
    prompts.push_back(prompt);
    if (trace != nullptr) {
      trace->push_back("llm");
    }
    if (responder) {
      return responder(prompt, calls++);
    }
    if (calls < static_cast<int>(script.size())) {
      return script[calls++];
    }
    SupervisorResponse fallback;
    fallback.text = "fallback final";
    ++calls;
    return fallback;
  }
};

class FakeProcessRunner : public kantoku::exec::IProcessRunner {
 public:
  kantoku::exec::ProcessRequest last_request;
  kantoku::exec::ProcessResult next_result;

  kantoku::exec::ProcessResult run(
      const kantoku::exec::ProcessRequest& request) override {
    last_request = request;
    return next_result;
  }
};

class FakeWorkBackend : public IWorkBackend {
 public:
  FakeWorkBackend(std::string backend_name, bool is_available)
      : name_(std::move(backend_name)), is_available_(is_available) {}

  std::string name() const override { return name_; }
  bool available() const override { return is_available_; }

  WorkRef dispatch(const DispatchRequest& request,
                   std::string* error) override {
    ++dispatch_calls;
    last_request = request;
    if (dispatch_ref.id.empty()) {
      if (error != nullptr) {
        *error = "fake backend has no work";
      }
      return {};
    }
    return dispatch_ref;
  }

  std::vector<SupervisorEvent> wait(const std::vector<WorkRef>& refs,
                                   int timeout_ms) override {
    (void)refs;
    last_wait_timeout_ms = timeout_ms;
    ++wait_calls;
    return wait_events;
  }

  WorkStatus status(const WorkRef& ref) const override {
    last_status_ref = ref;
    return next_status;
  }

  bool is_available_;
  WorkRef dispatch_ref;
  WorkStatus next_status;
  std::vector<SupervisorEvent> wait_events;
  DispatchRequest last_request;
  mutable WorkRef last_status_ref;
  int dispatch_calls = 0;
  int wait_calls = 0;
  int last_wait_timeout_ms = 0;

 private:
  std::string name_;
};

SupervisorResponse tool_response(const std::string& name,
                                 const nlohmann::json& arguments) {
  SupervisorResponse response;
  kantoku::llm::ToolCall call;
  call.id = "call_1";
  call.name = name;
  call.arguments =
      (arguments.is_null() ? nlohmann::json::object() : arguments).dump();
  response.tool_calls.push_back(call);
  return response;
}

SupervisorResponse final_response(const std::string& text) {
  SupervisorResponse response;
  response.text = text;
  return response;
}

SupervisorEvent make_event(SupervisorEventKind kind, const std::string& task_id,
                           const std::string& detail = {}) {
  SupervisorEvent event;
  event.kind = kind;
  event.id = "evt";
  event.task_id = task_id;
  event.job_id = "J-1";
  event.detail = detail;
  return event;
}

std::string extract_session_id(const std::string& text) {
  const std::size_t start = text.rfind("sess_");
  if (start == std::string::npos) {
    return {};
  }
  std::size_t end = start;
  while (end < text.size()) {
    const char c = text[end];
    const bool valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_';
    if (!valid) {
      break;
    }
    ++end;
  }
  return text.substr(start, end - start);
}

// ---------------------------------------------------------------------------
// Protocol
// ---------------------------------------------------------------------------

void test_action_protocol() {
  {
    const auto result =
        parse_supervisor_response(tool_response("exec", {{"command", "git status"}}));
    CHECK(result.ok);
    CHECK(result.action.kind == ActionKind::Tool);
    CHECK_EQ(result.action.tool_name, std::string("exec"));
  }
  {
    SupervisorResponse response;
    kantoku::llm::ToolCall a;
    a.name = "exec";
    a.arguments = R"({"command":"git status"})";
    kantoku::llm::ToolCall b;
    b.name = "read";
    b.arguments = R"({"path":"x"})";
    response.tool_calls = {a, b};
    const auto result = parse_supervisor_response(response);
    CHECK(!result.ok);
    CHECK(result.violation.code == ViolationCode::MultipleActions);
  }
  {
    const auto result = parse_supervisor_response(SupervisorResponse{});
    CHECK(!result.ok);
    CHECK(result.violation.code == ViolationCode::EmptyResponse);
  }
  {
    const auto result = parse_supervisor_response(tool_response(
        "exec", {{"command", "git status"}}));
    // arguments are always valid JSON via nlohmann; build a broken call.
    SupervisorResponse broken;
    kantoku::llm::ToolCall call;
    call.name = "exec";
    call.arguments = "{not json";
    broken.tool_calls.push_back(call);
    const auto parsed = parse_supervisor_response(broken);
    CHECK(!parsed.ok);
    CHECK(parsed.violation.code == ViolationCode::InvalidArgumentsJson);
    (void)result;
  }
  {
    const auto result = parse_supervisor_response(tool_response("write", {}));
    CHECK(!result.ok);
    CHECK(result.violation.code == ViolationCode::ForbiddenTool);
  }
  {
    const auto result = parse_supervisor_response(tool_response("dispatch", {}));
    CHECK(!result.ok);
    CHECK(result.violation.code == ViolationCode::MissingArgument);
  }
  {
    SupervisorResponse response;
    response.text = R"({"tool":"dispatch","arguments":{"taskIds":["T-1"]}})";
    const auto result = parse_supervisor_response(response);
    CHECK(result.ok);
    CHECK(result.action.kind == ActionKind::Dispatch);
  }
  {
    const auto result = parse_supervisor_response(final_response("done"));
    CHECK(result.ok);
    CHECK(result.action.kind == ActionKind::Final);
  }
  {
    SupervisorResponse response = tool_response("exec", {{"command", "ls"}});
    response.text = R"({"tool":"read","arguments":{"path":"x"}})";
    const auto result = parse_supervisor_response(response);
    CHECK(!result.ok);
    CHECK(result.violation.code == ViolationCode::MultipleActions);
  }
  {
    const std::string correction =
        correction_prompt(ProtocolViolation{ViolationCode::MultipleActions,
                                            "two actions"},
                          1);
    CHECK(contains(correction, "Protocol violation"));
    CHECK(contains(correction, "correction attempt 1"));
  }
}

// ---------------------------------------------------------------------------
// Brief
// ---------------------------------------------------------------------------

BriefInput rich_brief_input() {
  BriefInput input;
  input.timestamp = "2026-12-10 01:30:00";
  input.data_dir = "D:/wsgit/Proj/.kantoku";
  input.isolation_level = "host-guarded";
  input.tasks = {
      {"T-12", "Auth refactor", "running", 4, 2, 1, 1},
      {"T-15", "CLI tests", "queued", 0, 0, 0, 0},
      {"T-18", "Docs cleanup", "blocked", 3, 1, 0, 1},
      {"T-20", "Memory index", "running", 2, 0, 2, 0},
  };
  input.running = {
      {"J-44", "opencode", "02:14", "editing src/auth.cpp"},
      {"J-45", "codex", "00:31", "running tests"},
  };
  input.attention = {
      {"ESCALATE", "E-03", "T-12", "J-42",
       "Build failed twice with LNK2019", "[pin-dep|revert|stop]", ""},
      {"TRIAGE", "TR-08", "T-12", "J-41", "timeout_exceeded", "",
       "retry_raise_timeout x2"},
      {"APPROVAL", "appr_1", "", "", "session_manage archive awaits approval", "",
       ""},
  };
  input.usage = {18400, 0.04, 0.84, 142000, 0.19};
  input.sessions = {3, 2, 5};
  input.suggestions = {"compaction is repeating; split the context"};
  return input;
}

void test_brief() {
  const std::string brief = render_supervisor_brief(rich_brief_input());
  CHECK(brief.rfind("[SUPERVISOR BRIEF", 0) == 0);
  CHECK(contains(brief, "isolation: host-guarded"));
  CHECK(contains(brief, "Tasks: 4 open"));
  CHECK(contains(brief, "Running: J-44"));
  CHECK(contains(brief, "ESCALATE E-03"));
  CHECK(contains(brief, "TRIAGE"));
  CHECK(contains(brief, "APPROVAL"));
  CHECK(contains(brief, "Usage (session): sup=18.4k tok ($0.04, cache 84%)"));
  CHECK(contains(brief, "workers=142.0k tok ($0.19)"));
  CHECK(contains(brief, "Sessions: 3 active, 2 waiting, 5 total"));
  CHECK(contains(brief, "Suggest:"));
  CHECK(estimate_brief_tokens(brief) <= kBriefMaxTokens);

  // Minimal state omits empty sections.
  BriefInput minimal;
  minimal.timestamp = "now";
  const std::string minimal_brief = render_supervisor_brief(minimal);
  CHECK(!contains(minimal_brief, "Running:"));
  CHECK(!contains(minimal_brief, "Needs attention:"));
  CHECK(contains(minimal_brief, "Tasks: 0 open"));

  // Oversized state is capped.
  BriefInput huge = rich_brief_input();
  for (int i = 0; i < 80; ++i) {
    huge.tasks.push_back({"T-" + std::to_string(100 + i),
                          "A very long task title that keeps going and going",
                          "running", 6, 2, 2, 1});
    huge.attention.push_back({"TRIAGE", "TR-" + std::to_string(100 + i),
                              "T-" + std::to_string(100 + i), "J-9",
                              "output mismatch in a long worker log", "",
                              "inspect and retry"});
  }
  const std::string capped = render_supervisor_brief(huge);
  CHECK(estimate_brief_tokens(capped) <= kBriefMaxTokens);
  CHECK(contains(capped, "SUPERVISOR BRIEF"));
}

void test_session_suggestions() {
  SessionSuggestionSignals signals;
  CHECK(detect_session_suggestions(signals).empty());

  signals.recent_compactions = 2;
  CHECK_EQ(detect_session_suggestions(signals).size(), std::size_t(1));

  signals = {};
  signals.unrelated_task_groups = 2;
  CHECK_EQ(detect_session_suggestions(signals).size(), std::size_t(1));

  signals = {};
  signals.investigation_tokens = 30000;
  CHECK_EQ(detect_session_suggestions(signals).size(), std::size_t(1));

  signals = {};
  signals.open_tasks = 6;
  signals.active_sessions = 1;
  CHECK_EQ(detect_session_suggestions(signals).size(), std::size_t(1));

  signals = {};
  signals.attention_items = 3;
  CHECK_EQ(detect_session_suggestions(signals).size(), std::size_t(1));
}

// ---------------------------------------------------------------------------
// Policy / approvals
// ---------------------------------------------------------------------------

void test_policy() {
  PolicyEngine policy;
  CHECK(policy.evaluate("exec", {}).decision == PolicyDecision::Allow);
  CHECK(policy.evaluate("session_manage", {{"action", "archive"}}).decision ==
        PolicyDecision::Confirm);
  CHECK(policy.evaluate("task_manage", {{"action", "cancel"}}).decision ==
        PolicyDecision::Confirm);
  CHECK(policy.evaluate("write", {}).decision == PolicyDecision::Deny);
  CHECK(policy.evaluate("mcp_unknown", {}).decision ==
        PolicyDecision::Confirm);

  PolicyContext context;
  context.current_session_id = "sess_parent";
  context.is_descendant = [](const std::string& ancestor,
                             const std::string& node) {
    return ancestor == "sess_parent" && node == "sess_child";
  };
  CHECK(policy.evaluate("session_manage",
                        {{"action", "move"}, {"sessionId", "sess_child"}},
                        context)
            .decision == PolicyDecision::Allow);
  CHECK(policy.evaluate("session_manage",
                        {{"action", "move"}, {"sessionId", "sess_other"}},
                        context)
            .decision == PolicyDecision::Confirm);

  policy.set("dispatch", PolicyDecision::Deny, "no workers");
  CHECK(policy.evaluate("dispatch", {}).decision == PolicyDecision::Deny);
  CHECK(contains(policy.to_json().dump(), "dispatch"));

  {
    ApprovalGate gate([](const ApprovalRequest&) {
      return ApprovalOutcome::Approved;
    });
    ApprovalRequest request;
    request.tool = "session_manage";
    CHECK(gate.request(request) == ApprovalOutcome::Approved);
    CHECK(gate.pending().empty());
    CHECK_EQ(gate.decided().size(), std::size_t(1));
    CHECK(!gate.decided().front().first.id.empty());
  }
  {
    ApprovalGate gate([](const ApprovalRequest&) {
      return ApprovalOutcome::Pending;
    });
    ApprovalRequest request;
    request.id = "appr_x";
    request.tool = "kill_process";
    CHECK(gate.request(request) == ApprovalOutcome::Pending);
    CHECK_EQ(gate.pending().size(), std::size_t(1));
    CHECK(gate.decide("appr_x", ApprovalOutcome::Denied));
    CHECK(gate.pending().empty());
    CHECK(gate.decided().front().second == ApprovalOutcome::Denied);
  }
}

// ---------------------------------------------------------------------------
// Boundary guard
// ---------------------------------------------------------------------------

void test_boundary_guard() {
  std::string reason;
  CHECK(is_read_only_command("git status", &reason));
  CHECK(is_read_only_command("git log --oneline -5", &reason));
  CHECK(is_read_only_command("rg foo src", &reason));
  CHECK(is_read_only_command("Get-ChildItem -Recurse src", &reason));
  CHECK(is_read_only_command("cat src/main.cpp", &reason));
  CHECK(is_read_only_command("git diff -- src/main.cpp | head -40", &reason));

  CHECK(!is_read_only_command("rm -rf build", &reason));
  CHECK(contains(reason, "worker"));
  CHECK(!is_read_only_command("echo hi > out.txt", &reason));
  CHECK(contains(reason, "redirection"));
  CHECK(!is_read_only_command("git commit -m x", &reason));
  CHECK(!is_read_only_command("cmake --build build", &reason));
  CHECK(!is_read_only_command("npm install", &reason));
  CHECK(!is_read_only_command("pwsh -c \"Remove-Item -Recurse build\"", &reason));
  CHECK(!is_read_only_command("find . -name '*.o' -delete", &reason));
  CHECK(!is_read_only_command("some_unknown_tool --flag", &reason));

  SupervisorBoundaryGuard guard;
  const ExecVerdict default_verdict = guard.inspect_exec("git status", 0);
  CHECK(default_verdict.allowed);
  CHECK_EQ(default_verdict.effective_timeout_ms, 15000);

  const ExecVerdict clamped = guard.inspect_exec("git status", 120000);
  CHECK(clamped.allowed);
  CHECK_EQ(clamped.effective_timeout_ms, 30000);
  CHECK(!clamped.note.empty());

  const ExecVerdict blocked = guard.inspect_exec("rm -rf build", 0);
  CHECK(!blocked.allowed);
  CHECK_EQ(blocked.error_class, std::string("supervisor_boundary_violation"));
  CHECK_EQ(blocked.next_actions.size(), std::size_t(1));
  CHECK_EQ(blocked.next_actions.front(), std::string("use dispatch instead"));

  SupervisorBoundaryGuard limited(ExecGuardOptions{15000, 30000, 2});
  CHECK(limited.record_investigation());
  CHECK(limited.record_investigation());
  CHECK(!limited.record_investigation());
  CHECK(limited.over_investigation_limit());
  const ExecVerdict over = limited.inspect_exec("git status", 0);
  CHECK(!over.allowed);
  CHECK_EQ(over.error_class, std::string("supervisor_boundary_violation"));
  limited.record_productive();
  CHECK_EQ(limited.consecutive_investigation(), 0);
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------

void test_concurrency() {
  TicketLimiter limiter(2);
  const auto a = limiter.acquire("provider-a");
  const auto b = limiter.acquire("provider-a");
  const auto c = limiter.acquire("provider-a");
  CHECK(limiter.admitted(a));
  CHECK(limiter.admitted(b));
  CHECK(limiter.waiting(c));
  CHECK_EQ(limiter.active("provider-a"), 2);
  CHECK_EQ(limiter.queued("provider-a"), std::size_t(1));

  const auto other = limiter.acquire("provider-b");
  CHECK(limiter.admitted(other));

  const auto admitted = limiter.release(a);
  CHECK_EQ(admitted.size(), std::size_t(1));
  CHECK_EQ(admitted.front(), c);
  CHECK(limiter.admitted(c));
  CHECK_EQ(limiter.active("provider-a"), 2);

  limiter.release(b);
  limiter.release(c);
  CHECK_EQ(limiter.active("provider-a"), 0);
  CHECK_EQ(limiter.queued("provider-a"), std::size_t(0));
  limiter.release(other);

  SupervisorConcurrency concurrency;
  const auto llm1 = concurrency.acquire_llm("openai");
  const auto llm2 = concurrency.acquire_llm("openai");
  const auto llm3 = concurrency.acquire_llm("openai");
  CHECK_EQ(concurrency.active_llm("openai"), 2);
  CHECK_EQ(concurrency.waiting_llm("openai"), std::size_t(1));
  concurrency.release_llm(llm1);
  CHECK(concurrency.llm_limiter().admitted(llm3));
  concurrency.release_llm(llm2);
  concurrency.release_llm(llm3);

  std::vector<std::uint64_t> workers;
  for (int i = 0; i < 5; ++i) {
    workers.push_back(concurrency.acquire_worker());
  }
  CHECK_EQ(concurrency.active_workers(), 4);
  CHECK_EQ(concurrency.waiting_workers(), std::size_t(1));
  concurrency.release_worker(workers.front());
  CHECK(concurrency.worker_limiter().admitted(workers.back()));
  for (std::size_t i = 1; i < workers.size(); ++i) {
    concurrency.release_worker(workers[i]);
  }
}

// ---------------------------------------------------------------------------
// Supervisor tools
// ---------------------------------------------------------------------------

void test_supervisor_tools() {
  FakeRuntime runtime;
  FakeProcessRunner runner;
  kantoku::tools::ToolRegistry tools;
  kantoku::tools::SupervisorToolDeps deps;
  deps.runtime = &runtime;
  deps.process_runner = &runner;
  kantoku::tools::register_supervisor_tools(tools, deps);

  CHECK(tools.find("exec") != nullptr);
  CHECK(tools.find("task_manage") != nullptr);
  CHECK(tools.find("dispatch") != nullptr);
  CHECK(tools.find("resolve") != nullptr);
  CHECK(tools.find("memory") != nullptr);
  CHECK(tools.find("session_manage") != nullptr);
  CHECK(tools.find("write") == nullptr);
  CHECK(tools.find("edit") == nullptr);

  kantoku::tools::ToolContext context;
  runner.next_result.outcome = kantoku::exec::ProcessOutcome::Exited;
  runner.next_result.exit_code = 0;
  runner.next_result.std_out = "clean tree\n";

  const auto exec_ok = tools.invoke("exec", {{"command", "git status"}}, context);
  CHECK(exec_ok.ok);
  CHECK(contains(exec_ok.content, "clean tree"));
  CHECK_EQ(runner.last_request.timeout_ms, 15000);

  runner.next_result.exit_code = 3;
  runner.next_result.std_err = "boom";
  const auto exec_fail =
      tools.invoke("exec", {{"command", "git status"}}, context);
  CHECK(!exec_fail.ok);
  CHECK_EQ(exec_fail.error_class, std::string("command_exit_nonzero"));
  CHECK(!exec_fail.next_actions.empty());

  const auto created = tools.invoke(
      "task_manage", {{"action", "create"}, {"title", "New task"}}, context);
  CHECK(created.ok);
  CHECK_EQ(runtime.tasks.size(), std::size_t(1));
  const std::string created_id = runtime.tasks.begin()->first;

  const auto dispatched = tools.invoke(
      "dispatch", {{"taskIds", nlohmann::json::array({created_id})}}, context);
  CHECK(dispatched.ok);
  CHECK_EQ(runtime.dispatch_calls, 1);

  const auto missing = tools.invoke("task_manage", {{"action", "retry"}}, context);
  CHECK(!missing.ok);
  CHECK_EQ(missing.error_class, std::string("invalid_arguments"));

  const auto memory_missing_action =
      tools.invoke("memory", {{"query", "auth"}}, context);
  CHECK(!memory_missing_action.ok);
  CHECK_EQ(memory_missing_action.error_class, std::string("invalid_arguments"));

  const auto memory = tools.invoke(
      "memory", {{"action", "query"}, {"query", "auth"}}, context);
  CHECK(!memory.ok);
  CHECK_EQ(memory.error_class, std::string("memory_unavailable"));
}

// ---------------------------------------------------------------------------
// Session graph tool
// ---------------------------------------------------------------------------

void test_session_graph_tool() {
  kantoku::tools::ToolRegistry registry;
  nlohmann::json captured;
  kantoku::tools::SessionToolDeps deps;
  deps.handle = [&captured](const std::string& action,
                            const nlohmann::json& params) {
    captured = {{"action", action}, {"params", params}};
    return nlohmann::json{{"ok", true},
                          {"sessionId", params.value("sessionId", "")},
                          {"data", {{"version", 2}}}};
  };
  kantoku::tools::register_session_tools(registry, std::move(deps));

  CHECK(registry.find("session") != nullptr);
  CHECK(registry.find("publish_output") == nullptr);

  kantoku::tools::ToolContext context;
  context.session_id = "sess_self";
  const auto published = registry.invoke(
      "session",
      {{"action", "publish"},
       {"summary", "done"},
       {"decisions",
        nlohmann::json::array(
            {{{"key", "one"}, {"rationale", "because"}}})},
       {"attachments", nlohmann::json::array({"doc/tool.md"})}},
      context);
  CHECK(published.ok);
  CHECK(published.refresh_session);
  CHECK_EQ(captured.at("action").get<std::string>(),
           std::string("publish_output"));
  CHECK_EQ(captured.at("params").at("sessionId").get<std::string>(),
           std::string("sess_self"));
  CHECK_EQ(captured.at("params").at("output").at("summary").get<std::string>(),
           std::string("done"));
  CHECK_EQ(
      captured.at("params").at("output").at("decisions").at(0).at("key").get<std::string>(),
      std::string("one"));
  CHECK_EQ(
      captured.at("params").at("output").at("attachments").at(0).get<std::string>(),
      std::string("doc/tool.md"));

  const auto explicit_session = registry.invoke(
      "session",
      {{"action", "publish"},
       {"sessionId", "sess_other"},
       {"output", {{"ports", {{"summary", "custom"}}}}},
       {"rationale", "handoff"}},
      context);
  CHECK(explicit_session.ok);
  CHECK(!explicit_session.refresh_session);
  CHECK_EQ(captured.at("params").at("sessionId").get<std::string>(),
           std::string("sess_other"));
  CHECK_EQ(captured.at("params").at("output").at("ports").at("summary").get<std::string>(),
           std::string("custom"));
  CHECK_EQ(captured.at("params").at("rationale").get<std::string>(),
           std::string("handoff"));

  const auto empty = registry.invoke(
      "session", {{"action", "publish"}}, context);
  CHECK(!empty.ok);
  CHECK_EQ(empty.error_class, std::string("invalid_arguments"));

  const auto unknown = registry.invoke(
      "session", {{"action", "delete"}}, context);
  CHECK(!unknown.ok);
  CHECK(contains(unknown.error, "unknown session action"));
}

// ---------------------------------------------------------------------------
// ComfyUI tool
// ---------------------------------------------------------------------------

class FakeComfyHttp final : public kantoku::platform::IHttpClient {
 public:
  kantoku::platform::HttpResponse send(
      const kantoku::platform::HttpRequest& request) override {
    last_request = request;
    requests.push_back(request);
    kantoku::platform::HttpResponse response;
    response.status_code = 200;
    if (request.url.find("/prompt") != std::string::npos) {
      response.body = R"({"prompt_id":"p1","number":1,"node_errors":{}})";
    } else if (request.url.find("/history/p1") != std::string::npos) {
      response.body =
          R"({"p1":{"outputs":{"9":{"images":[{"filename":"out.png","subfolder":"","type":"output"}]}},"status":{"completed":true,"status_str":"success"}}})";
    } else if (request.url.find("/view?") != std::string::npos) {
      response.body = "hello";
    } else {
      response.status_code = 404;
      response.body = "{}";
    }
    return response;
  }

  kantoku::platform::HttpRequest last_request;
  std::vector<kantoku::platform::HttpRequest> requests;
};

void test_comfyui_tool() {
  const Path root = fresh_root();
  const Path workflow_dir = root / "misc" / "comfyui-workflows";
  std::error_code ec;
  fs::create_directories(workflow_dir, ec);
  {
    std::ofstream out(workflow_dir / "test.json", std::ios::binary);
    out << R"({
      "1": {"class_type": "CLIPTextEncode", "inputs": {"text": ""}},
      "2": {"class_type": "EmptyLatentImage", "inputs": {"width": 512, "height": 512, "batch_size": 1}},
      "3": {"class_type": "KSampler", "inputs": {
        "positive": ["1", 0], "negative": ["1", 0], "latent_image": ["2", 0],
        "seed": 0, "steps": 8, "cfg": 1.0, "sampler_name": "euler",
        "scheduler": "simple", "denoise": 1.0
      }}
    })";
  }

  FakeComfyHttp http;
  kantoku::tools::ToolRegistry registry;
  kantoku::plugins::PluginHostOptions plugin_options;
#ifdef KANTOKU_TEST_COMFYUI_PLUGIN_DIR
  plugin_options.bundled_plugins_dir = kantoku::platform::path_from_utf8(
      KANTOKU_TEST_COMFYUI_PLUGIN_DIR);
#else
  plugin_options.bundled_plugins_dir = root / "plugins";
#endif
  plugin_options.config_dir = root / "config";
  plugin_options.data_dir = root / "data";
  plugin_options.workspace = root;
  plugin_options.http = &http;
  kantoku::plugins::PluginHost plugin_host(std::move(plugin_options));
  plugin_host.register_tools(registry);
  const auto plugin_infos = plugin_host.list();
  CHECK_EQ(plugin_infos.size(), std::size_t{1});
  CHECK_EQ(plugin_infos[0].id, std::string("comfyui"));
  CHECK_EQ(plugin_infos[0].kind, std::string("dll"));
  CHECK_EQ(plugin_infos[0].source, std::string("bundled"));
  CHECK(registry.find("comfyui") != nullptr);
  CHECK(registry.find("comfyui")->plugin == "comfyui");
  CHECK(registry.find("comfyui")->side_effects);

  kantoku::tools::ToolContext context;
  context.workspace = root;
  context.data_dir = root;

  const auto workflows =
      registry.invoke("comfyui", {{"action", "workflows"}}, context);
  CHECK(workflows.ok);
  CHECK(contains(workflows.content, "test"));

  const auto configured = registry.invoke(
      "comfyui",
      {{"action", "config"}, {"baseUrl", "http://127.0.0.1:9999"}},
      context);
  CHECK(configured.ok);
  CHECK(contains(configured.content, "9999"));
  const auto read_config =
      registry.invoke("comfyui", {{"action", "config"}}, context);
  CHECK(read_config.ok);
  CHECK(contains(read_config.content, "9999"));

  const auto generated = registry.invoke(
      "comfyui",
      {{"action", "generate"},
       {"prompt", "a red apple"},
       {"workflow", "test"},
       {"size", "256x256"},
       {"n", 2}},
      context);
  CHECK(generated.ok);
  bool saw_prompt = false;
  for (const auto& request : http.requests) {
    if (request.url.find("/prompt") != std::string::npos) {
      saw_prompt = true;
      CHECK(request.url.find("127.0.0.1:9999") != std::string::npos);
      CHECK(contains(request.body, "a red apple"));
      CHECK(contains(request.body, "256"));
    }
  }
  CHECK(saw_prompt);
  const nlohmann::json payload =
      nlohmann::json::parse(generated.content, nullptr, false);
  CHECK(payload.is_object());
  CHECK_EQ(payload.value("promptId", std::string()), std::string("p1"));
  const auto& images = payload.at("images");
  CHECK(images.is_array());
  CHECK_EQ(images.size(), std::size_t{1});
  const std::string relative = images.at(0).value("path", std::string());
  CHECK(!relative.empty());
  const fs::path output = root / fs::path(relative);
  CHECK(fs::exists(output));
  {
    std::ifstream stream(output, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    CHECK_EQ(buffer.str(), std::string("hello"));
  }

  const auto remote = registry.invoke(
      "comfyui",
      {{"action", "generate"},
       {"prompt", "remote"},
       {"baseUrl", "http://example.com"}},
      context);
  CHECK(!remote.ok);
  CHECK_EQ(remote.error_class, std::string("invalid_arguments"));

  context.denied_dirs = {root};
  const auto denied = registry.invoke(
      "comfyui",
      {{"action", "generate"}, {"prompt", "denied"}, {"workflow", "test"}},
      context);
  CHECK(!denied.ok);
  CHECK_EQ(denied.error_class, std::string("permission_denied"));
}

// ---------------------------------------------------------------------------
// Session control regression: reload before save
// ---------------------------------------------------------------------------

void test_session_control_reloads() {
  const Path root = fresh_root();
  session::Session root_session = session::Session::create_in(
      root, "root purpose", root.string(), "P-RELOAD");
  const std::string root_id = root_session.header().id;
  SessionManagerOptions options;
  options.data_dir = root;
  options.workspace = root;
  SessionManager manager(options);
  manager.attach_root(root_session, "root purpose");

  const auto append_external = [](const fs::path& path,
                                  const std::string& text) {
    auto loaded = session::Session::load(path, nullptr);
    CHECK(loaded.has_value());
    if (loaded.has_value()) {
      loaded->append_message("user", text);
    }
  };

  // send(): a separate agent Session copy wrote to the same file.
  append_external(root_session.path(), "EXTERNAL-SEND-ENTRY");
  SessionManageRequest send;
  send.action = "send";
  send.session_id = root_id;
  send.message = "QUEUED-INPUT";
  CHECK(manager.handle(send).ok);
  CHECK(session_file_contains(root_session.path(), "EXTERNAL-SEND-ENTRY"));
  CHECK(session_file_contains(root_session.path(), "QUEUED-INPUT"));

  // port_set(): same reload requirement before appending the manual input.
  append_external(root_session.path(), "EXTERNAL-PORT-ENTRY");
  SessionManageRequest port_set;
  port_set.action = "port_set";
  port_set.session_id = root_id;
  port_set.port_name = "instructions";
  port_set.port_value = "PORT-VALUE";
  CHECK(manager.handle(port_set).ok);
  CHECK(session_file_contains(root_session.path(), "EXTERNAL-PORT-ENTRY"));
  CHECK(session_file_contains(root_session.path(), "PORT-VALUE"));

  // Create a child, then write to both its file and the parent's file from a
  // separate Session copy before publishing.
  SessionManageRequest create;
  create.action = "create";
  create.purpose = "RELOAD-CHILD";
  const auto created = manager.handle(create);
  CHECK(created.ok);
  const std::string child_id = created.session_id;
  const auto child = manager.session(child_id);
  CHECK(child.has_value());
  CHECK(!child_id.empty());
  if (!child.has_value()) {
    return;
  }
  append_external(child->path(), "EXTERNAL-CHILD-ENTRY");
  append_external(root_session.path(), "EXTERNAL-DELIVERY-ENTRY");

  SessionManageRequest publish;
  publish.action = "publish_output";
  publish.session_id = child_id;
  publish.output = {{"summary", "RELOAD-SUMMARY"}};
  const auto published = manager.handle(publish);
  CHECK(published.ok);
  CHECK_EQ(published.data.at("version").get<int>(), 1);
  CHECK_EQ(published.data.at("deliveredTo").get<std::string>(), root_id);

  // The publisher's own output entry must not erase the external entry.
  CHECK(session_file_contains(child->path(), "EXTERNAL-CHILD-ENTRY"));
  const auto child_after = session::Session::load(child->path(), nullptr);
  CHECK(child_after.has_value());
  bool saw_output = false;
  if (child_after.has_value()) {
    for (const auto& entry : child_after->entries()) {
      if (entry.type == session::EntryType::SessionOutput) {
        saw_output = true;
      }
    }
  }
  CHECK(saw_output);

  // Delivery to the parent must not erase the parent's newer entry.
  CHECK(session_file_contains(root_session.path(), "EXTERNAL-DELIVERY-ENTRY"));
  CHECK(session_file_contains(root_session.path(), "RELOAD-SUMMARY"));
}

// ---------------------------------------------------------------------------
// Session manager
// ---------------------------------------------------------------------------

void test_session_manager() {
  const Path root = fresh_root();
  session::Session root_session = session::Session::create_in(
      root, "root purpose", root.string(), "P-1");
  const std::string root_id = root_session.header().id;
  SessionManagerOptions options;
  options.data_dir = root;
  options.workspace = root;
  options.max_parent_depth = 3;
  SessionManager manager(options);
  manager.attach_root(root_session, "root purpose");

  // Simulate the agent loop's separate Session copy appending to the same
  // file.  publish_output must reload it before save() or the entry is lost.
  {
    auto external = session::Session::load(root_session.path(), nullptr);
    CHECK(external.has_value());
    if (external.has_value()) {
      external->append_message("user", "EXTERNAL-RUN-ENTRY");
    }
  }

  // Root publishes a summary so children inherit a parent summary.
  SessionManageRequest root_publish;
  root_publish.action = "publish_output";
  root_publish.output = {{"summary", "ROOT-SUMMARY"}};
  const auto root_publish_result = manager.handle(root_publish);
  CHECK(root_publish_result.ok);
  CHECK_EQ(root_publish_result.data.at("version").get<int>(), 1);

  {
    auto reloaded = session::Session::load(root_session.path(), nullptr);
    CHECK(reloaded.has_value());
    bool saw_external = false;
    bool saw_output = false;
    for (const auto& entry : reloaded->entries()) {
      if (entry.type == session::EntryType::Message &&
          entry.value.contains("content") &&
          entry.value.at("content").is_string() &&
          entry.value.at("content").get<std::string>() ==
              "EXTERNAL-RUN-ENTRY") {
        saw_external = true;
      }
      if (entry.type == session::EntryType::SessionOutput) {
        saw_output = true;
      }
    }
    CHECK(saw_external);
    CHECK(saw_output);
  }

  // Create a child: harness builds purpose + parent summary + task link.
  SessionManageRequest create;
  create.action = "create";
  create.purpose = "CHILD-PURPOSE";
  create.task_ids = {"T-1"};
  create.parent_session_id = root_id;
  create.has_parent_session_id = true;
  const auto created = manager.handle(create, "supervisor", "split work");
  CHECK(created.ok);
  CHECK_EQ(created.data.at("depth").get<int>(), 1);
  const std::string child_id = created.session_id;
  CHECK(!child_id.empty());
  CHECK(manager.is_descendant(manager.current_session_id(), child_id));

  const auto child = manager.session(child_id);
  CHECK(child.has_value());
  if (child.has_value()) {
    auto reloaded_child = session::Session::load(child->path(), nullptr);
    CHECK(reloaded_child.has_value());
    if (reloaded_child.has_value()) {
      CHECK_EQ(reloaded_child->header().parentSessionId, root_id);
    }
  }
  bool has_task_link = false;
  bool has_parent_summary = false;
  bool has_purpose = false;
  for (const auto& entry : child->entries()) {
    if (entry.type == session::EntryType::TaskLink) {
      has_task_link = true;
    }
    if (entry.type == session::EntryType::SessionInput) {
      const std::string content = entry.value.value("content", "");
      if (contains(content, "ROOT-SUMMARY")) {
        has_parent_summary = true;
      }
    }
    if (entry.type == session::EntryType::Message) {
      const std::string content = entry.value.value("content", "");
      if (contains(content, "CHILD-PURPOSE")) {
        has_purpose = true;
      }
    }
  }
  CHECK(has_task_link);
  CHECK(has_parent_summary);
  CHECK(has_purpose);

  // Harness header defaults survive in SessionManager's in-memory copy.
  SessionManageRequest harness_create;
  harness_create.action = "create";
  harness_create.purpose = "HARNESS-CHILD";
  harness_create.harness = "design";
  const auto harness_created = manager.handle(harness_create);
  CHECK(harness_created.ok);
  const auto harness_session = manager.session(harness_created.session_id);
  CHECK(harness_session.has_value());
  CHECK_EQ(harness_session->header().harness, std::string("design"));
  std::string harness_error;
  CHECK(manager.set_harness(child_id, "supervisor", &harness_error));
  const auto updated_child = manager.session(child_id);
  CHECK(updated_child.has_value());
  CHECK_EQ(updated_child->header().harness, std::string("supervisor"));

  // Publish from the child: only the summary travels to the parent.
  SessionManageRequest publish;
  publish.action = "publish_output";
  publish.session_id = child_id;
  publish.output = {{"summary", "CHILD-SUMMARY"},
                    {"decisions", nlohmann::json::array({{{"decision", "keep"}}})},
                    {"artifacts", nlohmann::json::array({"src/auth.cpp"})}};
  publish.rationale = "report result";
  const auto published = manager.handle(publish);
  CHECK(published.ok);
  CHECK_EQ(published.data.at("version").get<int>(), 1);
  CHECK_EQ(published.data.at("deliveredTo").get<std::string>(),
           root_id);

  std::ifstream parent_stream(root_session.path(), std::ios::binary);
  std::ostringstream parent_buffer;
  parent_buffer << parent_stream.rdbuf();
  const std::string parent_text = parent_buffer.str();
  CHECK(contains(parent_text, "CHILD-SUMMARY"));
  CHECK(contains(parent_text, child_id));
  CHECK(!contains(parent_text, "CHILD-PURPOSE"));

  std::ifstream child_stream(child->path(), std::ios::binary);
  std::ostringstream child_buffer;
  child_buffer << child_stream.rdbuf();
  CHECK(contains(child_buffer.str(), "session_output"));

  // Depth limit (the first child already sits at depth 1).
  std::string parent = child_id;
  for (int depth = 2; depth <= 3; ++depth) {
    SessionManageRequest nested;
    nested.action = "create";
    nested.purpose = "depth-" + std::to_string(depth);
    nested.session_id = parent;
    const auto result = manager.handle(nested);
    CHECK(result.ok);
    CHECK_EQ(result.data.at("depth").get<int>(), depth);
    parent = result.session_id;
  }
  SessionManageRequest too_deep;
  too_deep.action = "create";
  too_deep.purpose = "depth-4";
  too_deep.session_id = parent;
  const auto too_deep_result = manager.handle(too_deep);
  CHECK(!too_deep_result.ok);
  CHECK_EQ(too_deep_result.error_class, std::string("session_depth_exceeded"));
  CHECK(!too_deep_result.next_actions.empty());

  // Fork / branch / switch.
  SessionManageRequest fork;
  fork.action = "fork";
  fork.session_id = root_id;
  fork.purpose = "FORK-PURPOSE";
  const auto forked = manager.handle(fork);
  CHECK(forked.ok);

  const std::string root_entry = manager.session(root_id)->entries().front().id();
  SessionManageRequest branch;
  branch.action = "branch";
  branch.session_id = root_id;
  branch.entry_id = root_entry;
  CHECK(manager.handle(branch).ok);

  SessionManageRequest switch_request;
  switch_request.action = "switch";
  switch_request.session_id = child_id;
  CHECK(manager.handle(switch_request).ok);
  CHECK_EQ(manager.current_session_id(), child_id);

  // Rename updates the header, the graph node and the file on disk.
  SessionManageRequest rename;
  rename.action = "rename";
  rename.session_id = child_id;
  rename.title = "  RENAMED-CHILD  ";
  const auto renamed = manager.handle(rename);
  CHECK(renamed.ok);
  CHECK_EQ(renamed.data.at("title").get<std::string>(),
           std::string("RENAMED-CHILD"));
  const auto renamed_session = manager.session(child_id);
  CHECK(renamed_session.has_value());
  CHECK_EQ(renamed_session->header().title, std::string("RENAMED-CHILD"));
  CHECK(manager.node(child_id) != nullptr);
  CHECK_EQ(manager.node(child_id)->purpose, std::string("RENAMED-CHILD"));
  const kantoku::project::SessionNode* renamed_node =
      manager.graph().find(child_id);
  CHECK(renamed_node != nullptr);
  CHECK_EQ(renamed_node->purpose, std::string("RENAMED-CHILD"));
  const auto reloaded_child = session::Session::load(child->path());
  CHECK(reloaded_child.has_value());
  CHECK_EQ(reloaded_child->header().title, std::string("RENAMED-CHILD"));

  SessionManageRequest blank_rename;
  blank_rename.action = "rename";
  blank_rename.session_id = child_id;
  blank_rename.title = "   ";
  const auto blank_renamed = manager.handle(blank_rename);
  CHECK(!blank_renamed.ok);
  CHECK_EQ(blank_renamed.error_class, std::string("invalid_arguments"));

  // Archive requires confirmation.
  SessionManageRequest archive;
  archive.action = "archive";
  archive.session_id = child_id;
  const auto pending_archive = manager.handle(archive);
  CHECK(!pending_archive.ok);
  CHECK(pending_archive.needs_confirmation);
  CHECK_EQ(pending_archive.error_class, std::string("approval_required"));
  CHECK(manager.node(child_id)->status != "archived");

  archive.approved = true;
  const auto archived = manager.handle(archive, "supervisor", "cleanup");
  CHECK(archived.ok);
  CHECK_EQ(manager.node(child_id)->status, std::string("archived"));

  // Audit records carry actor and rationale.
  CHECK(manager.audit_log().size() >= 6);
  bool saw_supervisor = false;
  for (const auto& entry : manager.audit_log()) {
    if (entry.value("actor", "") == "supervisor") {
      saw_supervisor = true;
    }
  }
  CHECK(saw_supervisor);
}

void test_session_branch_fork_reload() {
  const Path root = fresh_root();
  session::Session root_session = session::Session::create_in(
      root, "branch root", root.string(), "P-1");
  const std::string root_id = root_session.header().id;
  SessionManagerOptions options;
  options.data_dir = root;
  options.workspace = root;
  SessionManager manager(options);
  manager.attach_root(root_session, "branch root");

  // Simulate an agent run appending entries to a separate Session copy after
  // the manager cached its copy.
  std::string m1;
  std::string m2;
  std::string m3;
  {
    auto external = session::Session::load(root_session.path(), nullptr);
    CHECK(external.has_value());
    if (external.has_value()) {
      m1 = external->append_message("user", "m1");
      m2 = external->append_message("assistant", "m2");
      m3 = external->append_message("user", "m3");
      CHECK(external->save());
    }
  }

  // Branching to the latest entry on disk succeeds and does not erase entries.
  SessionManageRequest branch;
  branch.action = "branch";
  branch.session_id = root_id;
  branch.entry_id = m3;
  const auto branched = manager.handle(branch);
  CHECK(branched.ok);
  if (branched.ok) {
    CHECK_EQ(branched.data.at("activeLeaf").get<std::string>(), m3);
    CHECK_EQ(branched.data.at("leafCount").get<std::size_t>(), std::size_t{1});
    CHECK_EQ(branched.data.at("branchEntries").get<std::size_t>(),
             std::size_t{3});
  }
  const auto after_branch = manager.session(root_id);
  CHECK(after_branch.has_value());
  if (after_branch.has_value()) {
    CHECK_EQ(after_branch->entries().size(), std::size_t{3});
    CHECK_EQ(after_branch->active_leaf(), m3);
    CHECK(after_branch->find(m1) != nullptr);
    CHECK(after_branch->find(m2) != nullptr);
    CHECK(after_branch->find(m3) != nullptr);
  }
  {
    const auto on_disk = session::Session::load(root_session.path(), nullptr);
    CHECK(on_disk.has_value());
    if (on_disk.has_value()) {
      CHECK_EQ(on_disk->entries().size(), std::size_t{3});
      CHECK_EQ(on_disk->active_leaf(), m3);
    }
  }

  // Branch from m1 on a separate copy and append m4; reload picks the new leaf.
  std::string m4;
  {
    auto external = session::Session::load(root_session.path(), nullptr);
    CHECK(external.has_value());
    if (external.has_value()) {
      CHECK(external->set_active_leaf(m1));
      m4 = external->append_message("assistant", "m4");
      CHECK(external->save());
    }
  }
  branch.entry_id = m4;
  const auto branched_latest = manager.handle(branch);
  CHECK(branched_latest.ok);
  {
    const auto on_disk = session::Session::load(root_session.path(), nullptr);
    CHECK(on_disk.has_value());
    if (on_disk.has_value()) {
      CHECK_EQ(on_disk->entries().size(), std::size_t{4});
      CHECK_EQ(on_disk->active_leaf(), m4);
    }
  }

  // Fork with an explicit entryId clones only the history up to that entry.
  SessionManageRequest fork;
  fork.action = "fork";
  fork.session_id = root_id;
  fork.entry_id = m2;
  fork.purpose = "FORK-AT-M2";
  const auto forked = manager.handle(fork);
  CHECK(forked.ok);
  CHECK(!forked.session_id.empty());
  CHECK_EQ(forked.data.at("entryId").get<std::string>(), m2);
  CHECK_EQ(forked.data.at("purpose").get<std::string>(),
           std::string("FORK-AT-M2"));
  const auto forked_session = manager.session(forked.session_id);
  CHECK(forked_session.has_value());
  if (forked_session.has_value()) {
    CHECK(forked_session->find(m1) != nullptr);
    CHECK(forked_session->find(m2) != nullptr);
    CHECK(forked_session->find(m3) == nullptr);
    CHECK(forked_session->find(m4) == nullptr);
    CHECK_EQ(forked_session->header().title, std::string("FORK-AT-M2"));
    const auto forked_disk =
        session::Session::load(forked_session->path(), nullptr);
    CHECK(forked_disk.has_value());
    if (forked_disk.has_value()) {
      CHECK_EQ(forked_disk->header().title, std::string("FORK-AT-M2"));
      CHECK(forked_disk->find(m3) == nullptr);
      CHECK(forked_disk->find(m4) == nullptr);
    }
  }
  if (const auto* graph_node = manager.graph().find(forked.session_id)) {
    CHECK_EQ(graph_node->purpose, std::string("FORK-AT-M2"));
  }

  SessionManageRequest bad_fork;
  bad_fork.action = "fork";
  bad_fork.session_id = root_id;
  bad_fork.entry_id = "missing-entry";
  const auto bad_fork_result = manager.handle(bad_fork);
  CHECK(!bad_fork_result.ok);
  CHECK_EQ(bad_fork_result.error_class, std::string("entry_not_found"));

  // A fork keeps the source harness but never inherits the source worktree
  // binding or worktree path; cwd falls back to the repository root.
  {
    const Path repo = root / "repo";
    fs::create_directories(repo);
    const Path source_worktree_path = repo / ".worktrees" / "sess_source";
    session::Session wt_source = session::Session::create_in(
        root, "worktree source", source_worktree_path.string(), "P-1");
    const std::string wt_source_id = wt_source.header().id;
    session::SessionWorktree worktree;
    worktree.session_id = wt_source_id;
    worktree.mode = "worktree";
    worktree.repo_root = repo.string();
    worktree.active_cwd = source_worktree_path.string();
    worktree.worktree_path = source_worktree_path.string();
    worktree.branch_name = "wt/" + wt_source_id;
    worktree.base_branch = "main";
    worktree.status = "active";
    wt_source.header().worktree = worktree;
    wt_source.header().cwd = source_worktree_path.string();
    wt_source.header().harness = "design";
    CHECK(!wt_source.append_message("user", "worktree history").empty());
    CHECK(wt_source.save());
    manager.attach_root(wt_source, "worktree source");

    SessionManageRequest wt_fork;
    wt_fork.action = "fork";
    wt_fork.session_id = wt_source_id;
    wt_fork.purpose = "FORK-FROM-WORKTREE";
    const auto wt_forked = manager.handle(wt_fork);
    CHECK(wt_forked.ok);
    CHECK(!wt_forked.session_id.empty());
    CHECK_EQ(wt_forked.data.at("purpose").get<std::string>(),
             std::string("FORK-FROM-WORKTREE"));
    CHECK(wt_forked.data.at("worktree").is_null());
    CHECK_EQ(wt_forked.data.at("cwd").get<std::string>(), repo.string());
    const auto wt_forked_session = manager.session(wt_forked.session_id);
    CHECK(wt_forked_session.has_value());
    if (wt_forked_session.has_value()) {
      CHECK(!wt_forked_session->header().worktree.has_value());
      CHECK_EQ(wt_forked_session->header().cwd, repo.string());
      CHECK(wt_forked_session->header().cwd != source_worktree_path.string());
      CHECK_EQ(wt_forked_session->header().harness, std::string("design"));
      CHECK_EQ(wt_forked_session->header().title,
               std::string("FORK-FROM-WORKTREE"));
    }
  }
}

// ---------------------------------------------------------------------------
// Supervisor loop
// ---------------------------------------------------------------------------

struct LoopEnvironment {
  FakeRuntime runtime;
  FakeEventSource events;
  FakeLlm llm;
  FakeProcessRunner process;
  kantoku::tools::ToolRegistry tools;
  std::vector<std::string> trace;
  std::unique_ptr<SupervisorLoop> loop;

  explicit LoopEnvironment(SupervisorLimits limits = {}) {
    runtime.trace = &trace;
    events.trace = &trace;
    llm.trace = &trace;
    events.delivered = [this](const SupervisorEvent& event) {
      if (event.kind == SupervisorEventKind::JobFailed) {
        runtime.fail_task(event.task_id);
      } else if (event.kind == SupervisorEventKind::JobSucceeded) {
        runtime.succeed_task(event.task_id);
      }
    };

    kantoku::tools::SupervisorToolDeps tool_deps;
    tool_deps.runtime = &runtime;
    tool_deps.process_runner = &process;
    kantoku::tools::register_supervisor_tools(tools, tool_deps);

    SupervisorLoopDeps deps;
    deps.llm = &llm;
    deps.runtime = &runtime;
    deps.events = &events;
    deps.tools = &tools;
    SupervisorLoopOptions options;
    options.goal = "Reach a green build";
    options.current_session_id = "sess_supervisor";
    loop = std::make_unique<SupervisorLoop>(deps, options, limits);
  }
};

void test_loop_full_cycle() {
  LoopEnvironment env;
  env.llm.script = {
      tool_response("task_manage", {{"action", "create"}, {"title", "Auth"}}),
      tool_response("task_manage", {{"action", "create"}, {"title", "CLI"}}),
      tool_response("dispatch",
                    {{"taskIds", nlohmann::json::array({"T-1", "T-2"})}}),
      tool_response("task_manage", {{"action", "retry"}, {"id", "T-1"}}),
      tool_response("task_manage", {{"action", "list"}}),
      final_response("all work is done"),
  };
  env.events.schedule(1, make_event(SupervisorEventKind::JobFailed, "T-1",
                                   "worker exited with code 2"));
  env.events.schedule(2, make_event(SupervisorEventKind::JobSucceeded, "T-2",
                                   "tests passed"));
  env.events.schedule(3, make_event(SupervisorEventKind::JobSucceeded, "T-1",
                                   "retry passed"));

  const SupervisorLoopResult result = env.loop->run();
  CHECK(result.reason == SupervisorStopReason::Final);
  CHECK_EQ(result.final_text, std::string("all work is done"));
  CHECK_EQ(result.llm_calls, 6);
  CHECK(result.waits >= 3);
  CHECK_EQ(env.runtime.dispatch_calls, 1);
  CHECK_EQ(env.runtime.retry_calls, 1);
  CHECK_EQ(env.runtime.tasks.at("T-1").status, kantoku::task::TaskStatus::Done);
  CHECK_EQ(env.runtime.tasks.at("T-2").status, kantoku::task::TaskStatus::Done);

  const std::vector<std::string> expected = {
      "llm", "create", "llm", "create", "llm", "dispatch", "wait",
      "llm", "retry",  "wait", "llm", "wait", "llm",
  };
  CHECK_EQ(env.trace, expected);

  // A completed tool action is replayed as structured tool_use/tool_result
  // history rather than a plain-text marker the model could imitate.
  bool saw_structured_call = false;
  bool saw_structured_result = false;
  for (const auto& message : env.llm.prompts.at(1).messages) {
    if (message.role == "assistant") {
      for (const auto& block : message.blocks) {
        if (block.type == kantoku::llm::ContentBlockType::ToolUse &&
            block.name == "task_manage") {
          saw_structured_call = true;
        }
      }
    }
    if (message.role == "tool") {
      for (const auto& block : message.blocks) {
        if (block.type == kantoku::llm::ContentBlockType::ToolResult) {
          saw_structured_result = true;
        }
      }
    }
  }
  CHECK(saw_structured_call);
  CHECK(saw_structured_result);

  // The brief is injected every turn and no raw worker output leaks in.
  CHECK_EQ(env.llm.prompts.size(), std::size_t(6));
  for (const auto& prompt : env.llm.prompts) {
    bool has_brief = false;
    for (const auto& message : prompt.messages) {
      if (contains(message.content, "SUPERVISOR BRIEF")) {
        has_brief = true;
      }
      CHECK(!contains(message.content, "RAW_WORKER_OUTPUT"));
    }
    CHECK(has_brief);
  }
}

void test_loop_approval() {
  // Denied path: the tool never runs.
  {
    LoopEnvironment env;
    env.runtime.tasks["T-1"] = kantoku::task::Task{
        .id = "T-1", .title = "Guarded", .status = kantoku::task::TaskStatus::Ready};
    env.llm.script = {
        tool_response("task_manage", {{"action", "cancel"}, {"id", "T-1"}}),
        final_response("stopped"),
    };
    env.loop->approvals().set_handler([](const ApprovalRequest&) {
      return ApprovalOutcome::Denied;
    });
    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::Final);
    CHECK_EQ(env.runtime.tasks.at("T-1").status,
             kantoku::task::TaskStatus::Ready);
    CHECK_EQ(env.loop->approvals().decided().size(), std::size_t(1));
    CHECK(env.loop->approvals().decided().front().second ==
          ApprovalOutcome::Denied);
    CHECK_EQ(result.events.size(), std::size_t(0));
  }

  // Pending path: an approval event wakes the loop, then the tool runs.
  {
    LoopEnvironment env;
    env.runtime.tasks["T-1"] = kantoku::task::Task{
        .id = "T-1", .title = "Guarded", .status = kantoku::task::TaskStatus::Ready};
    env.llm.script = {
        tool_response("task_manage", {{"action", "cancel"}, {"id", "T-1"}}),
        final_response("cancelled"),
    };
    env.loop->approvals().set_handler([](const ApprovalRequest&) {
      return ApprovalOutcome::Pending;
    });
    SupervisorEvent decided;
    decided.kind = SupervisorEventKind::ApprovalDecided;
    decided.id = "appr_1";
    decided.data = {{"approvalId", "appr_1"}, {"outcome", "approved"}};
    env.events.schedule(1, decided);

    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::Final);
    CHECK_EQ(env.runtime.tasks.at("T-1").status,
             kantoku::task::TaskStatus::Cancelled);
    CHECK_EQ(result.events.size(), std::size_t(2));
    CHECK(result.events.front().kind ==
          SupervisorEventKind::ApprovalRequested);
    CHECK(result.events.back().kind == SupervisorEventKind::ApprovalDecided);
    CHECK_EQ(env.loop->approvals().decided().size(), std::size_t(1));
    CHECK(env.loop->approvals().decided().front().second ==
          ApprovalOutcome::Approved);
  }
}

void test_loop_protocol_reprompt_and_escalation() {
  // Second violation escalates (max_reprompts = 1).
  {
    LoopEnvironment env;
    SupervisorLimits limits;
    limits.max_reprompts = 1;
    env.loop = std::make_unique<SupervisorLoop>(
        SupervisorLoopDeps{&env.llm, &env.runtime, &env.events, &env.tools,
                           nullptr},
        SupervisorLoopOptions{.goal = "goal"}, limits);
    SupervisorResponse multiple;
    multiple.tool_calls = {kantoku::llm::ToolCall{"a", "exec", R"({"command":"ls"})"},
                           kantoku::llm::ToolCall{"b", "read", R"({"path":"x"})"}};
    SupervisorResponse bad_json;
    bad_json.tool_calls = {
        kantoku::llm::ToolCall{"c", "exec", "{not json"}};
    env.llm.script = {multiple, bad_json};

    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::Escalated);
    CHECK_EQ(result.llm_calls, 2);
    CHECK_EQ(result.reprompts, 1);
    CHECK_EQ(env.runtime.escalation_list.size(), std::size_t(1));
    bool saw_correction = false;
    for (const auto& message : env.llm.prompts.at(1).messages) {
      if (contains(message.content, "Protocol violation")) {
        saw_correction = true;
      }
    }
    CHECK(saw_correction);
  }

  // One violation then recovery.
  {
    LoopEnvironment env;
    SupervisorLimits limits;
    limits.max_reprompts = 1;
    env.loop = std::make_unique<SupervisorLoop>(
        SupervisorLoopDeps{&env.llm, &env.runtime, &env.events, &env.tools,
                           nullptr},
        SupervisorLoopOptions{.goal = "goal"}, limits);
    SupervisorResponse multiple;
    multiple.tool_calls = {kantoku::llm::ToolCall{"a", "exec", R"({"command":"ls"})"},
                           kantoku::llm::ToolCall{"b", "read", R"({"path":"x"})"}};
    env.llm.script = {multiple, final_response("recovered")};
    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::Final);
    CHECK_EQ(result.llm_calls, 2);
    CHECK_EQ(result.reprompts, 1);
    CHECK_EQ(env.runtime.escalation_list.size(), std::size_t(0));
  }
}

void test_loop_limits() {
  // Max turns.
  {
    LoopEnvironment env;
    SupervisorLimits limits;
    limits.max_turns = 2;
    env.loop = std::make_unique<SupervisorLoop>(
        SupervisorLoopDeps{&env.llm, &env.runtime, &env.events, &env.tools,
                           nullptr},
        SupervisorLoopOptions{.goal = "goal"}, limits);
    env.llm.script = {
        tool_response("task_manage", {{"action", "list"}}),
        tool_response("task_manage", {{"action", "list"}, {"id", "x"}}),
        final_response("never reached"),
    };
    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::MaxTurns);
    CHECK_EQ(result.llm_calls, 2);
  }

  // Repeated identical action.
  {
    LoopEnvironment env;
    SupervisorLimits limits;
    limits.max_consecutive_same_action = 3;
    env.loop = std::make_unique<SupervisorLoop>(
        SupervisorLoopDeps{&env.llm, &env.runtime, &env.events, &env.tools,
                           nullptr},
        SupervisorLoopOptions{.goal = "goal"}, limits);
    const auto repeated =
        tool_response("task_manage", {{"action", "list"}});
    env.llm.script = {repeated, repeated, repeated, final_response("stop")};
    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::RepeatedAction);
    CHECK_EQ(result.llm_calls, 3);
  }

  // Token budget.
  {
    LoopEnvironment env;
    SupervisorLimits limits;
    limits.max_budget_tokens = 100;
    env.loop = std::make_unique<SupervisorLoop>(
        SupervisorLoopDeps{&env.llm, &env.runtime, &env.events, &env.tools,
                           nullptr},
        SupervisorLoopOptions{.goal = "goal"}, limits);
    SupervisorResponse first =
        tool_response("task_manage", {{"action", "list"}});
    first.usage.input_tokens = 60;
    first.usage.output_tokens = 40;
    env.llm.script = {first, final_response("never reached")};
    const auto result = env.loop->run();
    CHECK(result.reason == SupervisorStopReason::BudgetExceeded);
    CHECK_EQ(result.llm_calls, 1);
    CHECK_EQ(result.usage.total_tokens(), 100);
  }
}

void test_loop_session_flow() {
  const Path root = fresh_root();
  session::Session root_session =
      session::Session::create_in(root, "supervisor", root.string(), "P-1");
  SessionManagerOptions options;
  options.data_dir = root;
  options.workspace = root;
  SessionManager manager(options);
  manager.attach_root(root_session, "supervisor");

  FakeRuntime runtime;
  FakeEventSource events;
  FakeLlm llm;
  kantoku::tools::ToolRegistry tools;
  kantoku::tools::SupervisorToolDeps tool_deps;
  tool_deps.runtime = &runtime;
  tool_deps.sessions = &manager;
  kantoku::tools::register_supervisor_tools(tools, tool_deps);

  llm.responder = [](const SupervisorPrompt& prompt, int index) {
    if (index == 0) {
      return tool_response(
          "session_manage",
          {{"action", "create"},
           {"purpose", "CHILD-PURPOSE"},
           {"taskIds", nlohmann::json::array({"T-1"})}});
    }
    if (index == 1) {
      std::string child;
      for (auto it = prompt.messages.rbegin(); it != prompt.messages.rend();
           ++it) {
        child = extract_session_id(it->content);
        if (!child.empty()) {
          break;
        }
      }
      return tool_response(
          "session_manage",
          {{"action", "publish_output"},
           {"sessionId", child},
           {"output", {{"summary", "CHILD-SUMMARY"}}},
           {"rationale", "report result"}});
    }
    return final_response("delegated and reported");
  };

  SupervisorLoopDeps deps;
  deps.llm = &llm;
  deps.runtime = &runtime;
  deps.events = &events;
  deps.tools = &tools;
  deps.sessions = &manager;
  SupervisorLoop loop(deps, SupervisorLoopOptions{.goal = "delegate"});

  const auto result = loop.run();
  CHECK(result.reason == SupervisorStopReason::Final);
  CHECK_EQ(result.llm_calls, 3);

  std::string child;
  for (const auto& [id, info] : manager.nodes()) {
    if (!info.parent_id.empty()) {
      child = id;
    }
  }
  CHECK(!child.empty());
  const auto child_session = manager.session(child);
  CHECK(child_session.has_value());
  bool has_output = false;
  for (const auto& entry : child_session->entries()) {
    if (entry.type == session::EntryType::SessionOutput) {
      has_output = true;
      CHECK_EQ(entry.value.at("version").get<int>(), 1);
    }
  }
  CHECK(has_output);

  std::ifstream parent_stream(root_session.path(), std::ios::binary);
  std::ostringstream parent_buffer;
  parent_buffer << parent_stream.rdbuf();
  const std::string parent_text = parent_buffer.str();
  CHECK(contains(parent_text, "CHILD-SUMMARY"));
  CHECK(!contains(parent_text, "CHILD-PURPOSE"));
}

void test_task_worker_runtime() {
  const Path root = fresh_root();
  std::string error;
  kantoku::task::TaskStore store(root);
  CHECK(store.initialize(&error));

  kantoku::task::Task first;
  first.id = "T-1";
  first.title = "first";
  first.status = kantoku::task::TaskStatus::Ready;
  kantoku::task::Task second;
  second.id = "T-2";
  second.title = "second";
  second.status = kantoku::task::TaskStatus::Ready;
  CHECK(!store.create_task(first, &error).id.empty());
  CHECK(!store.create_task(second, &error).id.empty());

  std::atomic<int> launched{0};
  TaskWorkerRuntime runtime(
      store, [&launched](const kantoku::task::Task&) {
        ++launched;
        WorkerLaunchResult result;
        result.ok = true;
        result.exit_code = 0;
        result.summary = "worker ok";
        return result;
      },
      ConcurrencyLimits{2, 2});

  DispatchRequest request;
  request.task_ids = {"T-1", "T-2"};
  std::string dispatch_error;
  const auto jobs = runtime.dispatch(request, &dispatch_error);
  CHECK_EQ(jobs.size(), std::size_t(2));

  int events = 0;
  while (events < 2) {
    const auto event = runtime.wait_for_event(5000);
    if (!event.has_value()) {
      break;
    }
    ++events;
  }
  CHECK_EQ(events, 2);
  CHECK_EQ(launched.load(), 2);
  const auto finished_first = store.get_task("T-1");
  const auto finished_second = store.get_task("T-2");
  CHECK(finished_first.has_value());
  CHECK(finished_second.has_value());
  CHECK(finished_first->status == kantoku::task::TaskStatus::Done);
  CHECK(finished_second->status == kantoku::task::TaskStatus::Done);
  CHECK(!runtime.has_running_jobs());
}

void test_queueing_llm() {
  SupervisorConcurrency concurrency;
  FakeLlm inner;
  inner.script = {final_response("hello")};
  QueueingSupervisorLlm queueing(inner, concurrency, "provider-a");
  SupervisorPrompt prompt;
  const auto response = queueing.respond(prompt);
  CHECK_EQ(response.text, std::string("hello"));
  CHECK_EQ(concurrency.active_llm("provider-a"), 0);
}

// ---------------------------------------------------------------------------
// Work backends / supervisor harness tool set
// ---------------------------------------------------------------------------

void test_supervisor_tool_set() {
  const auto definitions = supervisor_tool_definitions();
  CHECK_EQ(definitions.size(), std::size_t(7));
  const std::vector<std::string> expected = {"read", "write", "edit",
                                            "dispatch", "wait", "status",
                                            "resolve"};
  for (const auto& name : expected) {
    const bool found = std::any_of(
        definitions.begin(), definitions.end(),
        [&](const kantoku::llm::LlmTool& tool) { return tool.name == name; });
    CHECK(found);
  }

  const ProtocolSchema write_schema = supervisor_protocol_schema(true);
  const auto write_ok = parse_supervisor_response(
      tool_response("write", {{"path", "doc/a.md"}, {"content", "x"}}),
      write_schema);
  CHECK(write_ok.ok);
  const auto wait_missing =
      parse_supervisor_response(tool_response("wait", {}), write_schema);
  CHECK(!wait_missing.ok);
  CHECK(wait_missing.violation.code == ViolationCode::MissingArgument);
  const auto dispatch_goal = parse_supervisor_response(
      tool_response("dispatch", {{"goal", "build it"}}), write_schema);
  CHECK(dispatch_goal.ok);

  const ProtocolSchema read_only_schema = supervisor_protocol_schema(false);
  const auto write_denied = parse_supervisor_response(
      tool_response("write", {{"path", "doc/a.md"}, {"content", "x"}}),
      read_only_schema);
  CHECK(!write_denied.ok);
  CHECK(write_denied.violation.code == ViolationCode::ForbiddenTool);
}

void test_work_backend_selection() {
  FakeWorkBackend hancho_backend("hancho", true);
  FakeWorkBackend session_backend("session", true);
  std::vector<IWorkBackend*> backends = {&hancho_backend, &session_backend};

  std::string error;
  IWorkBackend* selected = select_work_backend(backends, "", &error);
  CHECK(selected == &hancho_backend);
  CHECK(error.empty());

  hancho_backend.is_available_ = false;
  selected = select_work_backend(backends, "", &error);
  CHECK(selected == &session_backend);

  selected = select_work_backend(backends, "hancho", &error);
  CHECK(selected == nullptr);
  CHECK(contains(error, "available: session"));

  selected = select_work_backend(backends, "unknown", &error);
  CHECK(selected == nullptr);
  CHECK(contains(error, "unknown"));

  selected = select_work_backend(backends, "session", &error);
  CHECK(selected == &session_backend);
}

void test_session_work_backend() {
  FakeRuntime runtime;
  SessionWorkBackend backend(runtime);

  std::string error;
  DispatchRequest request;
  request.goal = "implement the widget";
  const WorkRef ref = backend.dispatch(request, &error);
  CHECK(error.empty());
  CHECK_EQ(ref.backend, std::string("session"));
  CHECK(!ref.id.empty());
  CHECK_EQ(runtime.tasks.size(), std::size_t(1));

  WorkerJob job;
  job.id = "J-9";
  job.task_id = runtime.tasks.begin()->first;
  job.state = JobState::Succeeded;
  job.summary = "Status: BLOCKED\nwaiting for credentials";
  runtime.job_list.push_back(job);

  const WorkStatus status = backend.status(WorkRef{"session", "J-9"});
  CHECK_EQ(status.state, std::string("succeeded"));
  CHECK_EQ(status.report_status, std::string("BLOCKED"));
  CHECK(contains(status.summary, "waiting for credentials"));

  CHECK_EQ(parse_report_status("Status: DONE\nall good"), std::string("DONE"));
  CHECK_EQ(parse_report_status("no report here"), std::string());
  CHECK_EQ(parse_report_status("Status: FAILED"), std::string("FAILED"));
}

void test_harness_supervisor_loop() {
  const Path root = fresh_root();
  FakeRuntime runtime;
  FakeEventSource events;
  FakeLlm llm;
  kantoku::tools::ToolRegistry tools;
  kantoku::tools::register_builtin_tools(tools, {});
  kantoku::tools::SupervisorToolDeps tool_deps;
  tool_deps.runtime = &runtime;
  kantoku::tools::register_supervisor_tools(tools, tool_deps);

  harness::ResolveInputs inputs;
  inputs.all_tools = &tools;
  inputs.workspace = root;
  inputs.session_write_dirs = {root / "doc"};
  inputs.variables["plan_dir"] = (root / "plans").string();
  kantoku::harness::HarnessDefinition definition;
  for (const auto& item : kantoku::harness::builtin_harnesses()) {
    if (item.id == "supervisor") {
      definition = item;
    }
  }
  CHECK_EQ(definition.id, std::string("supervisor"));
  const harness::ResolvedHarness resolved =
      kantoku::harness::resolve(definition, inputs);

  FakeWorkBackend hancho_backend("hancho", true);
  hancho_backend.dispatch_ref = WorkRef{"hancho", "H-1"};
  hancho_backend.next_status =
      WorkStatus{"running", "bt running", "DONE"};
  FakeWorkBackend session_backend("session", true);
  session_backend.dispatch_ref = WorkRef{"session", "J-1"};

  SupervisorLoopDeps deps;
  deps.llm = &llm;
  deps.runtime = &runtime;
  deps.events = &events;
  deps.tools = &tools;
  deps.work_backends = {&hancho_backend, &session_backend};
  SupervisorLoopOptions options;
  options.goal = "supervise";
  options.workspace = root;
  options.current_session_id = "sess_supervisor";
  options.harness = resolved;
  SupervisorLoop loop(deps, options);

  llm.script = {
      tool_response("dispatch", {{"goal", "do the work"}}),
      tool_response("status", {{"id", "H-1"}}),
      tool_response("dispatch", {{"backend", "bogus"}, {"goal", "x"}}),
      tool_response("write",
                    {{"path", "src/secret.txt"}, {"content", "nope"}}),
      final_response("done"),
  };

  const SupervisorLoopResult result = loop.run();
  CHECK(result.reason == SupervisorStopReason::Final);
  CHECK_EQ(result.final_text, std::string("done"));
  CHECK_EQ(hancho_backend.dispatch_calls, 1);
  CHECK_EQ(session_backend.dispatch_calls, 0);
  CHECK_EQ(hancho_backend.last_request.goal, std::string("do the work"));

  // Every turn exposes exactly the seven supervisor tools.
  for (const auto& prompt : llm.prompts) {
    std::vector<std::string> names;
    for (const auto& tool : prompt.tools) {
      names.push_back(tool.name);
    }
    std::sort(names.begin(), names.end());
    const std::vector<std::string> expected = {
        "dispatch", "edit", "read", "resolve", "status", "wait", "write"};
    CHECK(names == expected);
  }

  bool saw_status = false;
  bool saw_bad_backend = false;
  bool saw_write_denied = false;
  for (std::size_t index = 0; index < llm.prompts.size(); ++index) {
    for (const auto& message : llm.prompts[index].messages) {
      if (contains(message.content, "report=DONE")) {
        saw_status = true;
      }
      if (contains(message.content, "backend_unavailable")) {
        saw_bad_backend = true;
      }
      if (contains(message.content, "out_of_workspace") ||
          contains(message.content, "escapes the workspace boundary")) {
        saw_write_denied = true;
      }
    }
  }
  CHECK(saw_status);
  CHECK(saw_bad_backend);
  CHECK(saw_write_denied);
  CHECK(!std::filesystem::exists(root / "src" / "secret.txt"));
}

}  // namespace

int run_supervisor_tests() {
  const int before = kantoku_test::failures();
  test_action_protocol();
  test_brief();
  test_session_suggestions();
  test_policy();
  test_boundary_guard();
  test_concurrency();
  test_supervisor_tools();
  test_session_graph_tool();
  test_comfyui_tool();
  test_session_control_reloads();
  test_session_manager();
  test_session_branch_fork_reload();
  test_loop_full_cycle();
  test_loop_approval();
  test_loop_protocol_reprompt_and_escalation();
  test_loop_limits();
  test_loop_session_flow();
  test_task_worker_runtime();
  test_queueing_llm();
  test_supervisor_tool_set();
  test_work_backend_selection();
  test_session_work_backend();
  test_harness_supervisor_loop();
  return kantoku_test::failures() - before;
}

namespace {

struct SupervisorTestRegistrar {
  SupervisorTestRegistrar() { run_supervisor_tests(); }
};

const SupervisorTestRegistrar g_supervisor_test_registrar;

}  // namespace
