#include <chrono>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/hancho/hancho.h"
#include "core/hancho/hancho_bridge.h"
#include "core/hancho/hancho_client.h"
#include "core/supervisor/brief.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/supervisor_loop.h"
#include "core/supervisor/types.h"
#include "core/task/task.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using kantoku::platform::Path;
using namespace kantoku::hancho;
using kantoku::supervisor::BriefInput;
using kantoku::supervisor::SupervisorEventKind;
using kantoku::supervisor::SupervisorLoop;
using kantoku::supervisor::SupervisorLoopDeps;
using kantoku::supervisor::SupervisorLoopOptions;
using kantoku::supervisor::SupervisorLoopResult;
using kantoku::supervisor::SupervisorResponse;
using kantoku::supervisor::SupervisorStopReason;
using kantoku::supervisor::TaskWorkerRuntime;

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
  Path dir = test_root() / "hancho-tests" /
             (std::to_string(++g_temp_counter) + "-" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  kantoku::platform::ensure_directory(dir);
  return dir;
}

void write_text(const fs::path& path, const std::string& text) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

void append_text(const fs::path& path, const std::string& text) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::app);
  out << text;
}

void append_jsonl(const fs::path& path, const nlohmann::json& value) {
  append_text(path, value.dump() + "\n");
}

HanchoSettings enabled_settings(const fs::path& root) {
  HanchoSettings settings;
  settings.mode = HanchoMode::On;
  settings.enabled = true;
  settings.detected = true;
  settings.data_dir = root;
  settings.data_dir_source = "option";
  settings.poll_interval_ms = 10;
  settings.default_wait_sec = 1;
  settings.max_wait_sec = 60;
  settings.mirror_tasks = true;
  return settings;
}

void seed_queue(const fs::path& root, const std::string& state) {
  nlohmann::json job = {
      {"id", "job1"},
      {"taskqueue", "q1"},
      {"task_id", "task_a"},
      {"summary", "Hancho job one"},
      {"state", state},
      {"depends_on", nlohmann::json::array()},
      {"bt", {{"id", "bt1"}, {"node", "impl"}, {"run", 1}}},
      {"attempts", nlohmann::json::array({{{"exit_code", state == "failed" ? 1 : 0}}})},
  };
  nlohmann::json queue = {{"name", "q1"},
                          {"concurrency", 1},
                          {"paused", false},
                          {"jobs", nlohmann::json::array({job})}};
  write_text(root / "taskqueues" / "q1.json", queue.dump(2));
}

void seed_bt(const fs::path& root, const std::string& state) {
  nlohmann::json tree = {
      {"id", "bt1"},
      {"summary", "Behavior tree one"},
      {"state", state},
      {"taskqueue", "q1"},
      {"taskId", "task_a"},
      {"nodeRuns", 3},
      {"root",
       {{"type", "sequence"},
        {"id", "root"},
        {"status", {{"state", "running"}}},
        {"children",
         nlohmann::json::array(
             {{{"id", "impl"},
               {"type", "agent"},
               {"status", {{"state", "running"}}}}})}}}};
  write_text(root / "behaviortrees" / "bt1.json", tree.dump(2));
}

// ---------------------------------------------------------------------------
// Mode detection and fixed data-dir
// ---------------------------------------------------------------------------

void test_mode_detection() {
  const Path root = fresh_root();
  const Path workspace = root / "ws";
  kantoku::platform::ensure_directory(workspace);
  const Path kantoku_dir = workspace / ".kantoku";
  kantoku::platform::ensure_directory(kantoku_dir);

  HanchoSettings settings =
      resolve_hancho_settings(workspace, kantoku_dir);
  CHECK(settings.mode == HanchoMode::Auto);
  CHECK(!settings.enabled);
  CHECK_EQ(settings.data_dir,
           fs::absolute(workspace / ".hancho").lexically_normal());

  kantoku::platform::ensure_directory(workspace / ".hancho");
  settings = resolve_hancho_settings(workspace, kantoku_dir);
  CHECK(settings.enabled);
  CHECK(settings.detected);
  CHECK_EQ(settings.data_dir_source, std::string("workspace"));

  settings = resolve_hancho_settings(workspace, kantoku_dir, HanchoMode::Off);
  CHECK(!settings.enabled);
  CHECK_EQ(settings.mode, HanchoMode::Off);

  const Path missing = root / "missing-hancho";
  settings =
      resolve_hancho_settings(workspace, kantoku_dir, HanchoMode::On, missing);
  CHECK(settings.enabled);
  CHECK(!settings.detected);
  CHECK(!settings.error.empty());
  CHECK_EQ(settings.data_dir_source, std::string("option"));

  write_text(kantoku_dir / "config.json",
             R"({"hancho":{"mode":"off","dataDir":"custom-hancho","pollMs":5}})");
  settings = resolve_hancho_settings(workspace, kantoku_dir);
  CHECK(!settings.enabled);
  CHECK_EQ(settings.mode, HanchoMode::Off);
  CHECK_EQ(settings.data_dir,
           fs::absolute(workspace / "custom-hancho").lexically_normal());
  CHECK_EQ(settings.data_dir_source, std::string("config"));
  CHECK_EQ(settings.poll_interval_ms, 10);  // clamped to the minimum

  settings = resolve_hancho_settings(workspace, kantoku_dir, HanchoMode::Auto,
                                     workspace / ".hancho");
  CHECK_EQ(settings.data_dir_source, std::string("option"));
  CHECK(!settings.enabled);  // config mode=off still wins over detection
}

// ---------------------------------------------------------------------------
// Snapshot adapters
// ---------------------------------------------------------------------------

void test_snapshot_adapters() {
  const Path root = fresh_root() / ".hancho";
  kantoku::platform::ensure_directory(root);
  write_text(root / "tasks" / "task_a.json",
             R"({"id":"task_a","title":"Root task","state":"running",
                 "intent":"ship it","rev":4,"updatedAt":"2026-12-10 10:00:00"})");
  write_text(root / "taskqueues" / "q1.json", R"({
    "name":"q1","concurrency":2,"paused":false,
    "jobs":[
      {"id":"job1","taskqueue":"q1","task_id":"task_a","summary":"first",
       "state":"running","depends_on":[],
       "bt":{"id":"bt1","node":"impl","run":1},
       "attempts":[{"exit_code":0}]},
      {"id":"job2","taskqueue":"q1","task_id":"task_a","summary":"second",
       "state":"failed","depends_on":["job1"],"blocked_by":"job1",
       "attempts":[{"exit_code":1}]}
    ]})");
  write_text(root / "taskqueue_rev.json", R"({"last_rev":42})");
  seed_bt(root, "running");
  write_text(root / "triage" / "t1.json",
             R"({"id":"t1","taskId":"task_a","btId":"bt1","class":"idle_stall",
                 "state":"pending","detail":"no output for 10m",
                 "recommendations":["retry","inspect logs"]})");
  write_text(root / "usage" / "daily" / "2026-12.jsonl",
             nlohmann::json{{"inputTokens", 100},
                            {"outputTokens", 50},
                            {"cacheReadTokens", 10},
                            {"cacheWriteTokens", 0},
                            {"totalTokens", 150},
                            {"costUsd", 0.25},
                            {"runs", 1},
                            {"model", "opencode/subq"}}
                     .dump() +
                 "\n" +
                 nlohmann::json{{"inputTokens", 200},
                                {"outputTokens", 20},
                                {"totalTokens", 220},
                                {"costUsd", 0.5},
                                {"runs", 2},
                                {"model", "other"}}
                     .dump() +
                 "\n");
  write_text(root / "memory" / "records" / "2026-12.jsonl",
             nlohmann::json{{"text", "the build needs a clean cache"}}.dump() +
                 "\n" +
                 nlohmann::json{{"text", "windows paths must stay UTF-8"}}.dump() +
                 "\n");
  write_text(root / "processes_state.json",
             R"({"next_id":3,"processes":[
                  {"id":1,"name":"p1","state":"running","job_key":"job1",
                   "last_line":"tool: read"}]})");

  HanchoSnapshot snapshot = read_hancho_snapshot(root);
  CHECK(snapshot.loaded);
  CHECK(snapshot.error.empty());
  CHECK_EQ(snapshot.rev, std::string("42"));
  CHECK_EQ(snapshot.tasks.size(), std::size_t(1));
  CHECK_EQ(snapshot.queues.size(), std::size_t(1));
  CHECK_EQ(snapshot.jobs.size(), std::size_t(2));
  CHECK_EQ(snapshot.bts.size(), std::size_t(1));
  CHECK_EQ(snapshot.triage.size(), std::size_t(1));
  CHECK_EQ(snapshot.usage.total_tokens, 370LL);
  CHECK_EQ(snapshot.usage.runs, 3);
  CHECK(snapshot.usage.cost_usd > 0.74 && snapshot.usage.cost_usd < 0.76);
  CHECK_EQ(snapshot.memory.records, 2);
  CHECK_EQ(snapshot.processes.size(), std::size_t(1));

  const HanchoJobInfo* job1 = snapshot.find_job("job1");
  CHECK(job1 != nullptr);
  if (job1 != nullptr) {
    CHECK_EQ(job1->bt_id, std::string("bt1"));
    CHECK_EQ(job1->bt_node, std::string("impl"));
    CHECK_EQ(job1->attempts, 1);
  }
  const HanchoBtInfo* bt1 = snapshot.find_bt("bt1");
  CHECK(bt1 != nullptr);
  if (bt1 != nullptr) {
    CHECK_EQ(bt1->running_nodes.size(), std::size_t(1));
    CHECK_EQ(bt1->running_nodes.front(), std::string("impl"));
  }
  CHECK(snapshot.has_active_work());

  const auto matches = search_hancho_memory(root, "windows", 5);
  CHECK_EQ(matches.size(), std::size_t(1));

  const Path missing = fresh_root() / "nope";
  HanchoSnapshot unavailable = read_hancho_snapshot(missing);
  CHECK(!unavailable.loaded);
  CHECK(!unavailable.error.empty());
}

// ---------------------------------------------------------------------------
// Brief rendering
// ---------------------------------------------------------------------------

void test_brief_rendering() {
  const Path root = fresh_root() / ".hancho";
  kantoku::platform::ensure_directory(root);
  seed_queue(root, "running");
  seed_bt(root, "running");
  write_text(root / "usage" / "daily" / "2026-12.jsonl",
             nlohmann::json{{"inputTokens", 1000},
                            {"outputTokens", 500},
                            {"totalTokens", 1500},
                            {"costUsd", 1.25},
                            {"runs", 1}}
                     .dump() +
                 "\n");

  HanchoBridge bridge(enabled_settings(root));
  const kantoku::supervisor::BriefHancho digest = bridge.brief();
  CHECK_EQ(digest.mode, std::string("hancho"));
  CHECK_EQ(digest.data_dir, kantoku::platform::path_to_utf8(root));
  CHECK_EQ(digest.jobs_total, 1);
  CHECK_EQ(digest.running, 1);
  CHECK_EQ(digest.bts_active, 1);
  CHECK_EQ(digest.worker_tokens, 1500LL);
  CHECK(digest.active);

  BriefInput input;
  input.timestamp = "2026-12-10T00:00:00Z";
  input.data_dir = "D:/ws/.kantoku";
  input.hancho = digest;
  const std::string text =
      kantoku::supervisor::render_supervisor_brief(input, 2000);
  CHECK(text.find("Hancho [hancho]") != std::string::npos);
  CHECK(text.find("hancho-data-dir: " + digest.data_dir) != std::string::npos);
  CHECK(text.find("Queue q1") != std::string::npos);
  CHECK(text.find("BT bt1") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Event wake-ups
// ---------------------------------------------------------------------------

void test_event_wakeups() {
  const Path root = fresh_root() / ".hancho";
  kantoku::platform::ensure_directory(root);
  seed_queue(root, "running");
  const Path queue_events = root / "taskqueue-q1.events.jsonl";
  const Path bt_events = root / "bt-bt1.events.jsonl";
  write_text(queue_events,
             nlohmann::json{{"version", 1},
                            {"seq", 1},
                            {"type", "jobStarted"},
                            {"job_id", "job1"},
                            {"taskqueue", "q1"},
                            {"state", "running"}}
                     .dump() +
                 "\n");
  write_text(bt_events,
             nlohmann::json{{"btId", "bt1"},
                            {"seq", 1},
                            {"type", "nodeStarted"},
                            {"node", "impl"},
                            {"state", "running"}}
                     .dump() +
                 "\n");

  HanchoBridge bridge(enabled_settings(root));
  CHECK(bridge.has_active_work());

  append_jsonl(queue_events,
               {{"version", 1},
                {"seq", 2},
                {"type", "jobSucceeded"},
                {"job_id", "job1"},
                {"taskqueue", "q1"},
                {"state", "succeeded"},
                {"detail", "exit 0"}});
  append_jsonl(bt_events,
               {{"btId", "bt1"},
                {"seq", 2},
                {"type", "escalate"},
                {"node", "gate"},
                {"state", "waiting_user"},
                {"detail", "decide: continue or stop"}});
  // A duplicate seq must not produce a second wake-up.
  append_jsonl(queue_events,
               {{"version", 1},
                {"seq", 2},
                {"type", "jobSucceeded"},
                {"job_id", "job1"},
                {"taskqueue", "q1"},
                {"state", "succeeded"}});

  const auto events = bridge.poll_events();
  CHECK_EQ(events.size(), std::size_t(2));
  bool saw_success = false;
  bool saw_escalation = false;
  for (const auto& event : events) {
    if (event.kind == SupervisorEventKind::JobSucceeded) {
      saw_success = true;
      CHECK_EQ(event.job_id, std::string("job1"));
    }
    if (event.kind == SupervisorEventKind::EscalationArrived) {
      saw_escalation = true;
    }
  }
  CHECK(saw_success);
  CHECK(saw_escalation);
  CHECK(bridge.poll_events().empty());

  // A new triage card wakes the supervisor once.
  bridge.invalidate();
  write_text(root / "triage" / "t2.json",
             nlohmann::json{{"id", "t2"},
                            {"taskId", "task_a"},
                            {"class", "engine_switch"},
                            {"state", "pending"},
                            {"detail", "engine changed"}}
                 .dump());
  bridge.invalidate();
  const auto triage_events = bridge.poll_events();
  CHECK_EQ(triage_events.size(), std::size_t(1));
  if (!triage_events.empty()) {
    CHECK(triage_events.front().kind == SupervisorEventKind::TriageArrived);
    CHECK_EQ(triage_events.front().id, std::string("t2"));
  }
}

// ---------------------------------------------------------------------------
// taskqueue_wait / bt_wait
// ---------------------------------------------------------------------------

void test_waits() {
  const Path root = fresh_root() / ".hancho";
  kantoku::platform::ensure_directory(root);
  seed_queue(root, "running");
  seed_bt(root, "running");
  HanchoBridge bridge(enabled_settings(root));

  auto outcome = bridge.wait_for_jobs({"job1"}, 30);
  CHECK(outcome.ok);
  CHECK(outcome.timed_out);
  CHECK_EQ(outcome.state, std::string("timeout"));

  auto queue_outcome = bridge.wait_for_queue("q1", 30);
  CHECK(queue_outcome.ok);
  CHECK(queue_outcome.timed_out);

  queue_outcome = bridge.wait_for_queue("missing-queue", 30);
  CHECK(!queue_outcome.ok);
  CHECK_EQ(queue_outcome.error.error_class,
           std::string("taskqueue_not_found"));

  // A job that needs a decision wakes the waiter immediately instead of
  // sleeping until the timeout, and the queue wait reports it too.
  seed_queue(root, "waiting_user");
  outcome = bridge.wait_for_jobs({"job1"}, 5000);
  CHECK(outcome.ok);
  CHECK(!outcome.timed_out);
  CHECK_EQ(outcome.state, std::string("waiting_user"));

  queue_outcome = bridge.wait_for_queue("q1", 5000);
  CHECK(queue_outcome.ok);
  CHECK(!queue_outcome.timed_out);
  CHECK_EQ(queue_outcome.state, std::string("waiting_user"));

  seed_queue(root, "succeeded");
  outcome = bridge.wait_for_jobs({"job1"}, 500);
  CHECK(outcome.ok);
  CHECK(!outcome.timed_out);
  CHECK_EQ(outcome.state, std::string("finished"));
  CHECK(!outcome.lines.empty());

  outcome = bridge.wait_for_jobs({"does-not-exist"}, 30);
  CHECK(!outcome.ok);
  CHECK_EQ(outcome.error.error_class, std::string("job_not_found"));
  CHECK(!outcome.error.next_actions.empty());

  outcome = bridge.wait_for_jobs({}, 30);
  CHECK(!outcome.ok);
  CHECK_EQ(outcome.error.error_class, std::string("invalid_arguments"));

  auto bt_outcome = bridge.wait_for_bt({"bt1"}, 30);
  CHECK(bt_outcome.ok);
  CHECK(bt_outcome.timed_out);

  seed_bt(root, "waiting_user");
  bt_outcome = bridge.wait_for_bt({"bt1"}, 500);
  CHECK(bt_outcome.ok);
  CHECK(!bt_outcome.timed_out);
  CHECK_EQ(bt_outcome.state, std::string("waiting_user"));

  seed_bt(root, "succeeded");
  bt_outcome = bridge.wait_for_bt({"bt1"}, 500);
  CHECK(bt_outcome.ok);
  CHECK_EQ(bt_outcome.state, std::string("finished"));

  bt_outcome = bridge.wait_for_bt({"missing-bt"}, 30);
  CHECK(!bt_outcome.ok);
  CHECK_EQ(bt_outcome.error.error_class, std::string("bt_not_found"));
}

// ---------------------------------------------------------------------------
// Error normalization
// ---------------------------------------------------------------------------

void test_error_normalization() {
  HanchoError none = normalize_hancho_error({{"ok", true}});
  CHECK(none.empty());

  HanchoError not_found = normalize_hancho_error(
      {{"ok", false}, {"error", "job not found"}, {"hint", "check the id"}});
  CHECK_EQ(not_found.error_class, std::string("hancho_error"));
  CHECK(not_found.summary.find("job not found") != std::string::npos);
  CHECK(not_found.summary.find("check the id") != std::string::npos);
  CHECK(!not_found.next_actions.empty());

  HanchoError blocked = normalize_hancho_error(
      {{"ok", false},
       {"error", {{"message", "dependency is blocked"},
                  {"class", "dependency_blocked"}}}});
  CHECK_EQ(blocked.error_class, std::string("dependency_blocked"));
  CHECK_EQ(blocked.summary, std::string("dependency is blocked"));
  bool mentions_blocking = false;
  for (const auto& action : blocked.next_actions) {
    if (action.find("block") != std::string::npos) {
      mentions_blocking = true;
    }
  }
  CHECK(mentions_blocking);

  HanchoError with_actions = normalize_hancho_error(
      {{"ok", false},
       {"error", "permit required"},
       {"errorClass", "permission_denied"},
       {"nextActions", nlohmann::json::array({"request a permit"})}});
  CHECK_EQ(with_actions.error_class, std::string("permission_denied"));
  CHECK_EQ(with_actions.next_actions.size(), std::size_t(1));
}

// ---------------------------------------------------------------------------
// CLI client (mock runner, no process is spawned)
// ---------------------------------------------------------------------------

class FakeProcessRunner : public kantoku::exec::IProcessRunner {
 public:
  kantoku::exec::ProcessRequest last_request;
  std::string stdout_text = R"({"ok":true,"version":"0.12.0"})";
  int exit_code = 0;

  kantoku::exec::ProcessResult run(
      const kantoku::exec::ProcessRequest& request) override {
    last_request = request;
    kantoku::exec::ProcessResult result;
    result.outcome = kantoku::exec::ProcessOutcome::Exited;
    result.exit_code = exit_code;
    result.std_out = stdout_text;
    return result;
  }
};

void test_cli_client() {
  std::vector<std::string> captured;
  auto runner = [&captured](const std::vector<std::string>& args,
                            int timeout_ms) {
    captured = args;
    HanchoCliResult result;
    result.ok = true;
    result.exit_code = 0;
    result.json = {{"ok", true},
                   {"jobs", nlohmann::json::array()},
                   {"timeoutMs", timeout_ms}};
    return result;
  };
  HanchoClient client(runner, fs::path("D:/ws/.hancho"));
  nlohmann::json status = client.status(5);
  CHECK(status.at("ok").get<bool>());
  CHECK(std::find(captured.begin(), captured.end(), "status") !=
        captured.end());
  CHECK(std::find(captured.begin(), captured.end(), "--brief") !=
        captured.end());
  CHECK(std::find(captured.begin(), captured.end(), "--limit") !=
        captured.end());

  client.taskqueue_wait("q1", 7, 1234);
  CHECK(std::find(captured.begin(), captured.end(), "taskqueue") !=
        captured.end());
  CHECK(std::find(captured.begin(), captured.end(), "q1") != captured.end());
  CHECK(std::find(captured.begin(), captured.end(), "--since") !=
        captured.end());

  client.bt_wait("bt1", 3, 9, 500);
  CHECK(std::find(captured.begin(), captured.end(), "bt") != captured.end());
  CHECK(std::find(captured.begin(), captured.end(), "--since-event-seq") !=
        captured.end());

  auto failing = [](const std::vector<std::string>&, int) {
    HanchoCliResult result;
    result.ok = false;
    result.exit_code = 1;
    result.error = "boom";
    result.json = {
        {"ok", false}, {"error", "boom"}, {"hint", "retry later"}};
    return result;
  };
  HanchoClient failing_client(failing, fs::path("D:/ws/.hancho"));
  HanchoError error;
  const nlohmann::json failed = failing_client.call({"status"}, 10, &error);
  CHECK(!failed.at("ok").get<bool>());
  CHECK_EQ(error.summary, std::string("boom (retry later)"));

  FakeProcessRunner process;
  auto cli_runner = make_cli_runner(process, fs::path("C:/Hancho/hancho-cli.exe"),
                                   fs::path("D:/ws/.hancho"));
  const HanchoCliResult cli_result = cli_runner({"status", "--brief"}, 5000);
  CHECK(cli_result.ok);
  CHECK_EQ(cli_result.json.at("version").get<std::string>(),
           std::string("0.12.0"));
  CHECK(process.last_request.argv.size() >= 5);
  CHECK(process.last_request.argv.front().find("hancho-cli.exe") !=
        std::string::npos);
  CHECK(std::find(process.last_request.argv.begin(),
                  process.last_request.argv.end(),
                  "--data-dir") != process.last_request.argv.end());
}

// ---------------------------------------------------------------------------
// Task Store mirror
// ---------------------------------------------------------------------------

void test_bridge_query_cli() {
  const Path root = fresh_root() / ".hancho";
  kantoku::platform::ensure_directory(root);
  seed_queue(root, "running");

  std::vector<std::string> captured;
  auto runner = [&captured](const std::vector<std::string>& args, int) {
    captured = args;
    HanchoCliResult result;
    result.ok = true;
    result.json = {{"ok", true}, {"fromCli", true}};
    return result;
  };
  HanchoBridge bridge(enabled_settings(root), runner);
  const nlohmann::json live = bridge.query("status", "", "", 5);
  CHECK(live.contains("fromCli"));
  CHECK_EQ(live.at("source").get<std::string>(), std::string("hancho-cli"));
  CHECK(std::find(captured.begin(), captured.end(), "status") !=
        captured.end());
  CHECK(std::find(captured.begin(), captured.end(), "--brief") !=
        captured.end());

  // A failing CLI falls back to the data dir, keeping the normalized error.
  auto failing = [](const std::vector<std::string>&, int) {
    HanchoCliResult result;
    result.ok = false;
    result.json = {{"ok", false}, {"error", "hancho core is not running"}};
    return result;
  };
  HanchoBridge fallback(enabled_settings(root), failing);
  const nlohmann::json offline = fallback.query("taskqueue", "", "", 5);
  CHECK_EQ(offline.at("source").get<std::string>(), std::string("data-dir"));
  CHECK(offline.contains("cliError"));
  CHECK_EQ(offline.at("jobs").size(), std::size_t(1));
}

void test_task_mirror() {
  const Path root = fresh_root();
  const Path hancho_root = root / ".hancho";
  kantoku::platform::ensure_directory(hancho_root);
  write_text(hancho_root / "tasks" / "task_a.json",
             R"({"id":"task_a","title":"Root task","state":"running","rev":1})");
  seed_queue(hancho_root, "running");

  HanchoBridge bridge(enabled_settings(hancho_root));
  const auto projected = bridge.project_tasks();
  CHECK_EQ(projected.size(), std::size_t(2));  // HT-task_a + H-job1

  bool saw_task = false;
  bool saw_job = false;
  for (const auto& item : projected) {
    if (item.id == "HT-task_a") {
      saw_task = true;
      CHECK(item.status == kantoku::task::TaskStatus::Running);
    }
    if (item.id == "H-job1") {
      saw_job = true;
      CHECK(item.status == kantoku::task::TaskStatus::Running);
      CHECK_EQ(item.backend.at("type").get<std::string>(),
               std::string("hancho"));
      CHECK_EQ(item.parent_id.value_or(""), std::string("HT-task_a"));
    }
  }
  CHECK(saw_task);
  CHECK(saw_job);

  kantoku::task::TaskStore store(root / "kantoku");
  std::string error;
  CHECK(store.initialize(&error));
  CHECK(merge_hancho_tasks(store, projected, &error) > 0);
  const auto stored = store.get_task("H-job1", &error);
  CHECK(stored.has_value());
  if (stored.has_value()) {
    CHECK_EQ(stored->backend.at("queue").get<std::string>(),
             std::string("q1"));
  }
  CHECK_EQ(merge_hancho_tasks(store, projected, &error), 0);

  seed_queue(hancho_root, "succeeded");
  bridge.invalidate();
  CHECK(merge_hancho_tasks(store, bridge.project_tasks(), &error) > 0);
  const auto updated = store.get_task("H-job1", &error);
  CHECK(updated.has_value());
  if (updated.has_value()) {
    CHECK(updated->status == kantoku::task::TaskStatus::Done);
  }
}

// ---------------------------------------------------------------------------
// Supervisor loop integration
// ---------------------------------------------------------------------------

class ScriptedLlm : public kantoku::supervisor::ISupervisorLlm {
 public:
  std::vector<SupervisorResponse> responses;
  std::vector<kantoku::supervisor::SupervisorPrompt> prompts;
  std::size_t index = 0;

  SupervisorResponse respond(
      const kantoku::supervisor::SupervisorPrompt& prompt) override {
    prompts.push_back(prompt);
    if (index >= responses.size()) {
      SupervisorResponse empty;
      empty.text = "no more scripted responses";
      return empty;
    }
    return responses[index++];
  }
};

void test_supervisor_loop_integration() {
  const Path root = fresh_root();
  const Path hancho_root = root / ".hancho";
  kantoku::platform::ensure_directory(hancho_root);
  seed_queue(hancho_root, "succeeded");
  seed_bt(hancho_root, "succeeded");

  HanchoBridge bridge(enabled_settings(hancho_root));

  kantoku::task::TaskStore store(root / "kantoku");
  std::string error;
  CHECK(store.initialize(&error));
  TaskWorkerRuntime runtime(store, nullptr);
  ScriptedLlm llm;
  {
    SupervisorResponse first;
    kantoku::llm::ToolCall call;
    call.name = "taskqueue_wait";
    call.arguments = R"({"jobIds":["job1"],"timeoutSec":5})";
    first.tool_calls.push_back(call);
    llm.responses.push_back(first);
  }
  {
    SupervisorResponse second;
    second.text = "all Hancho jobs are done";
    llm.responses.push_back(second);
  }

  SupervisorLoopDeps deps;
  deps.llm = &llm;
  deps.runtime = &runtime;
  deps.events = &runtime;
  deps.hancho = &bridge;
  SupervisorLoopOptions options;
  options.goal = "supervise Hancho";
  options.workspace = root;
  options.data_dir = root / "kantoku";
  SupervisorLoop loop(deps, options);
  const SupervisorLoopResult result = loop.run();
  CHECK(result.reason == SupervisorStopReason::Final);
  CHECK_EQ(result.final_text, std::string("all Hancho jobs are done"));
  CHECK_EQ(result.turns, 2);
  CHECK(!llm.prompts.empty());
  if (!llm.prompts.empty()) {
    bool has_wait_tool = false;
    for (const auto& tool : llm.prompts.front().tools) {
      if (tool.name == "taskqueue_wait") {
        has_wait_tool = true;
      }
    }
    CHECK(has_wait_tool);
    bool brief_mentions_hancho = false;
    for (const auto& message : llm.prompts.front().messages) {
      if (message.content.find("Hancho [hancho]") != std::string::npos) {
        brief_mentions_hancho = true;
      }
    }
    CHECK(brief_mentions_hancho);
  }
  const auto mirrored = store.get_task("H-job1", &error);
  CHECK(mirrored.has_value());
}

void test_real_data_dir_smoke() {
  const auto smoke_dir = kantoku::platform::get_env("KANTOKU_HANCHO_SMOKE_DIR");
  if (!smoke_dir.has_value() || smoke_dir->empty()) {
    return;
  }
  const Path root = kantoku::platform::path_from_utf8(*smoke_dir);
  const HanchoSnapshot snapshot = read_hancho_snapshot(root);
  CHECK(snapshot.loaded);
  CHECK(!snapshot.queues.empty());
  CHECK(!snapshot.jobs.empty());

  HanchoSettings settings;
  settings.mode = HanchoMode::On;
  settings.enabled = true;
  settings.detected = true;
  settings.data_dir = root;
  settings.poll_interval_ms = 50;
  HanchoBridge bridge(settings);
  const auto digest = bridge.brief();
  CHECK_EQ(digest.data_dir, kantoku::platform::path_to_utf8(root));
  CHECK(digest.jobs_total > 0);
  BriefInput input;
  input.hancho = digest;
  const std::string brief =
      kantoku::supervisor::render_supervisor_brief(input, 2000);
  CHECK(brief.find(kantoku::platform::path_to_utf8(root)) != std::string::npos);
}

}  // namespace

int main() {
  test_mode_detection();
  test_snapshot_adapters();
  test_brief_rendering();
  test_event_wakeups();
  test_waits();
  test_error_normalization();
  test_cli_client();
  test_bridge_query_cli();
  test_task_mirror();
  test_supervisor_loop_integration();
  test_real_data_dir_smoke();
  return kantoku_test::failures() == 0 ? 0 : 1;
}
