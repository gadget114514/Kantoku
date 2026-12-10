#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "core/task/task.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using kantoku::platform::Path;
using namespace kantoku::task;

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
  Path dir = test_root() / "task-tests" /
             (std::to_string(++g_temp_counter) + "-" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(dir, ec);
  kantoku::platform::ensure_directory(dir);
  return dir;
}

Task make_task(const std::string& id, const std::string& title,
               TaskStatus status) {
  Task task;
  task.id = id;
  task.title = title;
  task.status = status;
  return task;
}

bool contains_value(const std::vector<std::string>& values,
                    const std::string& value) {
  for (const auto& item : values) {
    if (item == value) {
      return true;
    }
  }
  return false;
}

void test_crud_and_persistence() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));
  CHECK(fs::exists(root / "tasks" / "index.json"));

  Task first = make_task("T-1", "First task", TaskStatus::Ready);
  first.priority = 5;
  const Task created = store.create_task(first, &error);
  CHECK_EQ(created.id, std::string("T-1"));
  CHECK(error.empty());

  auto loaded = store.get_task("T-1", &error);
  CHECK(loaded.has_value());
  CHECK_EQ(loaded->title, std::string("First task"));
  CHECK_EQ(loaded->status, TaskStatus::Ready);
  CHECK_EQ(loaded->priority, 5);
  CHECK(fs::exists(root / "tasks" / "T-1.json"));

  Task duplicate = make_task("T-1", "Duplicate", TaskStatus::Ready);
  error.clear();
  const Task rejected = store.create_task(duplicate, &error);
  CHECK(rejected.id.empty());
  CHECK(!error.empty());

  loaded->title = "Updated task";
  loaded->priority = 9;
  CHECK(store.update_task(*loaded, &error));
  auto updated = store.get_task("T-1", &error);
  CHECK(updated.has_value());
  CHECK_EQ(updated->title, std::string("Updated task"));
  CHECK_EQ(updated->priority, 9);

  Task second = make_task("T-2", "Second", TaskStatus::Draft);
  CHECK_EQ(store.create_task(second, &error).id, std::string("T-2"));
  auto all = store.list_tasks(&error);
  CHECK_EQ(all.size(), std::size_t{2});
  CHECK_EQ(all.front().id, std::string("T-1"));

  // A fresh store instance must see the persisted state.
  TaskStore reopened(root);
  CHECK(reopened.initialize(&error));
  CHECK(reopened.get_task("T-2", &error).has_value());

  CHECK(store.delete_task("T-1", &error));
  CHECK(!store.get_task("T-1", &error).has_value());
  CHECK_EQ(store.list_tasks(&error).size(), std::size_t{1});
}

void test_status_transitions() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));
  CHECK_EQ(store.create_task(make_task("T-1", "Lifecycle", TaskStatus::Draft),
                             &error)
               .id,
           std::string("T-1"));

  error.clear();
  CHECK(!store.set_status("T-1", TaskStatus::Running, &error));
  CHECK(!error.empty());

  CHECK(store.set_status("T-1", TaskStatus::Ready, &error));
  CHECK(store.set_status("T-1", TaskStatus::Queued, &error));
  CHECK(store.set_status("T-1", TaskStatus::Running, &error));
  CHECK(store.set_status("T-1", TaskStatus::Verifying, &error));
  CHECK(store.set_status("T-1", TaskStatus::Done, &error));

  auto task = store.get_task("T-1", &error);
  CHECK(task.has_value());
  CHECK_EQ(task->status, TaskStatus::Done);

  const auto events = store.read_events(&error);
  CHECK(!events.empty());
  bool saw_transition = false;
  for (const auto& event : events) {
    if (event.type == "status_changed" && event.to == "done") {
      saw_transition = true;
    }
  }
  CHECK(saw_transition);
}

void test_dependency_resolution() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  CHECK_EQ(store.create_task(make_task("A", "A", TaskStatus::Ready), &error).id,
           std::string("A"));
  Task b = make_task("B", "B", TaskStatus::Blocked);
  b.depends_on = {"A"};
  CHECK_EQ(store.create_task(b, &error).id, std::string("B"));
  Task c = make_task("C", "C", TaskStatus::Blocked);
  c.depends_on = {"B"};
  CHECK_EQ(store.create_task(c, &error).id, std::string("C"));

  auto ready = store.ready_task_ids(&error);
  CHECK(contains_value(ready, "A"));
  CHECK(!contains_value(ready, "B"));
  CHECK(!contains_value(ready, "C"));

  auto a = store.get_task("A", &error);
  CHECK(a.has_value());
  CHECK(store.all_dependencies_done(*a, &error));

  CHECK(store.complete_task("A", "supervisor", "ok", &error));
  auto b_after = store.get_task("B", &error);
  CHECK(b_after.has_value());
  CHECK_EQ(b_after->status, TaskStatus::Ready);

  CHECK(store.complete_task("B", "supervisor", "ok", &error));
  auto c_after = store.get_task("C", &error);
  CHECK(c_after.has_value());
  CHECK_EQ(c_after->status, TaskStatus::Ready);

  ready = store.ready_task_ids(&error);
  CHECK(contains_value(ready, "C"));
}

void test_cycle_detection() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  Task a = make_task("A", "A", TaskStatus::Ready);
  a.depends_on = {"B"};
  CHECK_EQ(store.create_task(a, &error).id, std::string("A"));
  Task b = make_task("B", "B", TaskStatus::Ready);
  b.depends_on = {"A"};
  error.clear();
  CHECK(store.create_task(b, &error).id.empty());
  CHECK(error.find("cycle") != std::string::npos);

  Task c = make_task("C", "C", TaskStatus::Ready);
  CHECK_EQ(store.create_task(c, &error).id, std::string("C"));
  Task d = make_task("D", "D", TaskStatus::Ready);
  d.depends_on = {"C"};
  CHECK_EQ(store.create_task(d, &error).id, std::string("D"));

  error.clear();
  CHECK(!store.add_dependency("C", "D", &error));
  CHECK(error.find("cycle") != std::string::npos);
  CHECK(!store.has_cycle());

  error.clear();
  CHECK(!store.add_dependency("D", "D", &error));

  const std::string markdown =
      "## X Alpha\nDepends on: Y\n\n## Y Beta\nDepends on: X\n";
  ImportResult result = store.import_markdown(markdown, false, &error);
  CHECK(!result.ok);
  CHECK(!result.errors.empty());
}

void test_takeover_unblocks_successors() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  CHECK_EQ(store.create_task(make_task("T-1", "Stuck", TaskStatus::Running),
                             &error)
               .id,
           std::string("T-1"));
  Task dependent = make_task("T-2", "Dependent", TaskStatus::Blocked);
  dependent.depends_on = {"T-1"};
  CHECK_EQ(store.create_task(dependent, &error).id, std::string("T-2"));

  CHECK(store.take_over("T-1", "human", "worker hung", &error));
  auto taken = store.get_task("T-1", &error);
  CHECK(taken.has_value());
  CHECK_EQ(taken->status, TaskStatus::Done);
  auto successor = store.get_task("T-2", &error);
  CHECK(successor.has_value());
  CHECK_EQ(successor->status, TaskStatus::Ready);

  bool saw_takeover = false;
  for (const auto& event : store.read_events(&error)) {
    if (event.type == "takeover" && event.actor == "human" &&
        event.reason == "worker hung") {
      saw_takeover = true;
    }
  }
  CHECK(saw_takeover);
}

void test_success_verification() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  Task task = make_task("V-1", "Verify", TaskStatus::Verifying);
  task.success.exit_code = 0;
  task.success.output_regex = "100% tests passed";
  nlohmann::json schema = {
      {"type", "object"},
      {"required", {"ok", "count"}},
      {"properties",
       {{"ok", {{"type", "boolean"}}},
        {"count", {{"type", "integer"}}}}}};
  task.success.output_schema = schema;
  CHECK_EQ(store.create_task(task, &error).id, std::string("V-1"));

  ExecResult passing;
  passing.exit_code = 0;
  passing.output = "100% tests passed\n{\"ok\": true, \"count\": 3}";
  VerificationResult ok = verify_success(task, passing);
  CHECK(ok.success);
  CHECK(ok.failures.empty());

  ExecResult failing;
  failing.exit_code = 1;
  failing.output = "0% tests passed {\"ok\": false}";
  VerificationResult bad = verify_success(task, failing);
  CHECK(!bad.success);
  CHECK(bad.failures.size() >= 2);

  Task file_task = make_task("V-2", "Files", TaskStatus::Verifying);
  const Path artifact = root / "build" / "app.exe";
  kantoku::platform::ensure_directory(artifact.parent_path());
  std::ofstream(artifact, std::ios::binary) << "binary";
  file_task.success.files_newer = {kantoku::platform::path_to_utf8(artifact)};

  ExecResult file_result;
  file_result.started_at = "2000-01-01T00:00:00Z";
  CHECK(verify_success(file_task, file_result).success);

  file_result.started_at = "2999-01-01T00:00:00Z";
  VerificationResult old = verify_success(file_task, file_result);
  CHECK(!old.success);

  Task broken_schema = make_task("V-3", "Schema", TaskStatus::Verifying);
  broken_schema.success.output_schema = schema;
  ExecResult not_json;
  not_json.output = "not json";
  CHECK(!verify_success(broken_schema, not_json).success);

  ExecResult missing_field;
  missing_field.output = "{\"ok\": true}";
  VerificationResult missing = verify_success(broken_schema, missing_field);
  CHECK(!missing.success);
  CHECK(!missing.failures.empty());
}

void test_markdown_import() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  const std::string markdown =
      "## 100-1 Foundation\n"
      "Build the platform layer.\n"
      "\n"
      "## 101-1 Task Store\n"
      "Depends on: 100-1\n"
      "\n"
      "## 101-2 Runner\n"
      "Depends on: 100-1, 101-1\n";

  auto bullet = parse_markdown_cards("## B Beta\n- Depends on: A\n", &error);
  CHECK_EQ(bullet.size(), std::size_t{1});
  CHECK_EQ(bullet[0].depends_on.size(), std::size_t{1});
  CHECK_EQ(bullet[0].depends_on.front(), std::string("A"));

  auto parsed = parse_markdown_cards(markdown, &error);
  CHECK_EQ(parsed.size(), std::size_t{3});
  CHECK_EQ(parsed[0].id, std::string("100-1"));
  CHECK_EQ(parsed[0].title, std::string("Foundation"));
  CHECK_EQ(parsed[1].depends_on.size(), std::size_t{1});
  CHECK_EQ(parsed[2].depends_on.size(), std::size_t{2});

  ImportResult result = store.import_markdown(markdown, false, &error);
  CHECK(result.ok);
  CHECK_EQ(result.imported_ids.size(), std::size_t{3});

  auto foundation = store.get_task("100-1", &error);
  CHECK(foundation.has_value());
  CHECK_EQ(foundation->status, TaskStatus::Ready);

  auto store_task = store.get_task("101-1", &error);
  CHECK(store_task.has_value());
  CHECK_EQ(store_task->status, TaskStatus::Blocked);
  CHECK_EQ(store_task->depends_on.size(), std::size_t{1});

  auto runner = store.get_task("101-2", &error);
  CHECK(runner.has_value());
  CHECK_EQ(runner->depends_on.size(), std::size_t{2});

  CHECK(store.complete_task("100-1", "import", "done", &error));
  auto store_after = store.get_task("101-1", &error);
  CHECK(store_after.has_value());
  CHECK_EQ(store_after->status, TaskStatus::Ready);

  CHECK(store.complete_task("101-1", "import", "done", &error));
  auto runner_after = store.get_task("101-2", &error);
  CHECK(runner_after.has_value());
  CHECK_EQ(runner_after->status, TaskStatus::Ready);

  error.clear();
  ImportResult duplicate = store.import_markdown(markdown, false, &error);
  CHECK(!duplicate.ok);
  ImportResult overwrite = store.import_markdown(markdown, true, &error);
  CHECK(overwrite.ok);
}

void test_escalation_and_triage() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  CHECK_EQ(store.create_task(make_task("T-1", "Needs decision",
                                       TaskStatus::Ready),
                             &error)
               .id,
           std::string("T-1"));

  Escalation escalation = store.create_escalation(
      "T-1", "Which database?", "Pick the backing store.",
      {"postgres", "sqlite"}, {{"excerpt", "two candidates"}}, &error);
  CHECK_EQ(escalation.id, std::string("E-1"));
  CHECK(!escalation.id.empty());
  auto waiting = store.get_task("T-1", &error);
  CHECK(waiting.has_value());
  CHECK_EQ(waiting->status, TaskStatus::WaitingDecision);

  error.clear();
  CHECK(!store.answer_escalation("E-1", "postgres", "", &error));
  CHECK(!error.empty());

  error.clear();
  CHECK(!store.answer_escalation("E-1", "mysql", "because", &error));
  CHECK(!error.empty());

  CHECK(store.answer_escalation("E-1", "postgres",
                                "Team already operates postgres.", &error));
  auto answered = store.get_escalation("E-1", &error);
  CHECK(answered.has_value());
  CHECK(answered->answered);
  CHECK_EQ(answered->answer, std::string("postgres"));
  CHECK_EQ(answered->rationale, std::string("Team already operates postgres."));

  auto resumed = store.get_task("T-1", &error);
  CHECK(resumed.has_value());
  CHECK_EQ(resumed->status, TaskStatus::Ready);

  auto list = store.list_escalations(&error);
  CHECK_EQ(list.size(), std::size_t{1});

  CHECK_EQ(store.create_task(make_task("T-2", "Failing", TaskStatus::Failed),
                             &error)
               .id,
           std::string("T-2"));
  TriageCard card = store.create_triage("T-2", "timeout", "worker timed out",
                                        {}, &error);
  CHECK_EQ(card.id, std::string("TR-1"));
  CHECK(contains_value(card.recommendations, "retry_raise_timeout"));
  CHECK_EQ(store.list_triage(&error).size(), std::size_t{1});

  ExecResult timed_out;
  timed_out.exit_code = 124;
  timed_out.output = "command timed out";
  CHECK_EQ(classify_failure(timed_out), std::string("timeout"));

  ExecResult build;
  build.exit_code = 1;
  build.output = "error LNK2019: unresolved external symbol";
  CHECK_EQ(classify_failure(build), std::string("build_error"));

  ExecResult fast;
  fast.exit_code = 1;
  CHECK_EQ(classify_failure(fast), std::string("fast_exit"));
  CHECK(contains_value(default_recommendations("timeout"),
                       "retry_raise_timeout"));
}

void test_hierarchy_and_events() {
  const Path root = fresh_root();
  std::string error;
  TaskStore store(root);
  CHECK(store.initialize(&error));

  CHECK_EQ(store.create_task(make_task("T-1", "Parent", TaskStatus::Ready),
                             &error)
               .id,
           std::string("T-1"));
  Task child = make_task("T-1.1", "Child", TaskStatus::Ready);
  child.parent_id = "T-1";
  child.labels = {"backend", "p1"};
  CHECK_EQ(store.create_task(child, &error).id, std::string("T-1.1"));

  auto loaded = store.get_task("T-1.1", &error);
  CHECK(loaded.has_value());
  CHECK(loaded->parent_id.has_value());
  CHECK_EQ(*loaded->parent_id, std::string("T-1"));
  CHECK_EQ(loaded->labels.size(), std::size_t{2});

  Task grandchild = make_task("T-1.1.1", "Grandchild", TaskStatus::Ready);
  grandchild.parent_id = "T-1.1";
  CHECK_EQ(store.create_task(grandchild, &error).id, std::string("T-1.1.1"));

  // Re-parenting that would create a parent cycle must be rejected.
  auto parent = store.get_task("T-1", &error);
  CHECK(parent.has_value());
  parent->parent_id = "T-1.1.1";
  error.clear();
  CHECK(!store.update_task(*parent, &error));
  CHECK(!error.empty());

  const auto events = store.read_events(&error);
  bool saw_created = false;
  for (const auto& event : events) {
    if (event.type == "created" && event.task_id == "T-1.1") {
      saw_created = true;
    }
  }
  CHECK(saw_created);
}

}  // namespace

int run_task_tests() {
  const int before = kantoku_test::failures();
  test_crud_and_persistence();
  test_status_transitions();
  test_dependency_resolution();
  test_cycle_detection();
  test_takeover_unblocks_successors();
  test_success_verification();
  test_markdown_import();
  test_escalation_and_triage();
  test_hierarchy_and_events();
  return kantoku_test::failures() - before;
}

namespace {

// Register the task suite without editing the shared test runner.  The
// existing harness only calls known entry points, so run during static
// initialization and let main() report the accumulated failures.
struct TaskTestRegistrar {
  TaskTestRegistrar() { run_task_tests(); }
};

const TaskTestRegistrar g_task_test_registrar;

}  // namespace
