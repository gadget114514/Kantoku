#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/platform.h"

namespace kantoku::task {

// Task lifecycle states.  The normal flow is
// draft -> ready -> queued -> running -> verifying -> done, with the control
// states blocked / waiting_decision / paused / failed / cancelled available at
// any point.
enum class TaskStatus {
  Draft,
  Ready,
  Queued,
  Running,
  Verifying,
  Done,
  Blocked,
  WaitingDecision,
  Paused,
  Failed,
  Cancelled,
};

std::string_view to_string(TaskStatus status);
std::optional<TaskStatus> parse_status(std::string_view text);
bool is_terminal(TaskStatus status);
bool is_valid_transition(TaskStatus from, TaskStatus to);

// Machine-checkable success criteria (design §6.2).
struct SuccessCriteria {
  std::optional<int> exit_code;
  std::vector<std::string> files_newer;
  std::optional<std::string> output_regex;
  std::optional<nlohmann::json> output_schema;
};

// A Task / Card.  Tasks live independently of sessions and can be linked from
// any number of sessions.
struct Task {
  std::string id;
  std::optional<std::string> project_id;
  std::optional<std::string> parent_id;
  std::string title;
  TaskStatus status = TaskStatus::Draft;
  int priority = 0;
  std::vector<std::string> depends_on;
  std::vector<std::string> labels;
  std::vector<std::string> linked_sessions;
  nlohmann::json backend = nlohmann::json::object();
  nlohmann::json spec = nlohmann::json::object();
  SuccessCriteria success;
  nlohmann::json execution = nlohmann::json::object();
  nlohmann::json artifacts = nlohmann::json::object();
  std::vector<std::string> notes;
  std::string created_at;
  std::string updated_at;
  // Unknown keys are preserved so newer fields survive a round trip.
  nlohmann::json extra = nlohmann::json::object();
};

nlohmann::json task_to_json(const Task& task);
Task task_from_json(const nlohmann::json& json);

// Result of running a task's worker, fed into verify_success().
struct ExecResult {
  std::optional<int> exit_code;
  std::string output;
  // ISO-8601 UTC timestamp marking when execution started.  filesNewer
  // compares file mtimes against this value (falling back to the task
  // timestamps when it is absent).
  std::optional<std::string> started_at;
};

struct VerificationResult {
  bool success = false;
  std::vector<std::string> failures;
  nlohmann::json details = nlohmann::json::object();
};

VerificationResult verify_success(const Task& task, const ExecResult& result);

// Minimal JSON-Schema subset validator supporting "type", "required",
// "properties" and "items".
bool validate_output_schema(const nlohmann::json& value,
                            const nlohmann::json& schema,
                            std::string* error = nullptr);

// Append-only state transition record stored in <tasks>/events.jsonl.
struct Event {
  std::string timestamp;
  std::string type;
  std::string task_id;
  std::string from;
  std::string to;
  std::string actor;
  std::string reason;
  nlohmann::json data = nlohmann::json::object();

  nlohmann::json to_json() const;
  static Event from_json(const nlohmann::json& json);
};

// First-class escalation packet (design §6.4).
struct Escalation {
  std::string id;
  std::string task_id;
  std::string question;
  std::string guidance;
  std::vector<std::string> expect;
  nlohmann::json context = nlohmann::json::object();
  std::string answer;
  std::string rationale;
  std::string status = "open";
  bool answered = false;
  std::string created_at;
  std::string answered_at;
};

nlohmann::json escalation_to_json(const Escalation& escalation);
Escalation escalation_from_json(const nlohmann::json& json);

// Triage card for a failed task (design §6.4).
struct TriageCard {
  std::string id;
  std::string task_id;
  std::string failure_class;
  std::string detail;
  std::vector<std::string> recommendations;
  std::string created_at;
};

nlohmann::json triage_to_json(const TriageCard& card);
TriageCard triage_from_json(const nlohmann::json& json);

// Failure classification helpers.
std::string classify_failure(const ExecResult& result);
std::vector<std::string> default_recommendations(std::string_view failure_class);

// Hancho-compatible Markdown card import ("## <id> <title>", "Depends on:").
struct ParsedCard {
  std::string id;
  std::string title;
  std::vector<std::string> depends_on;
  std::string body;
};

std::vector<ParsedCard> parse_markdown_cards(std::string_view markdown,
                                             std::string* error = nullptr);

struct ImportResult {
  bool ok = false;
  std::vector<std::string> imported_ids;
  std::vector<std::string> errors;
};

// Persistent Task Store rooted at <data-dir>/tasks/.
//
// Layout:
//   <root>/index.json            summary index
//   <root>/<task-id>.json        one file per task
//   <root>/events.jsonl          append-only transition log
//   <root>/escalations/<id>.json
//   <root>/triage/<id>.json
class TaskStore {
 public:
  explicit TaskStore(platform::Path data_dir, std::string subdir = "tasks");

  bool initialize(std::string* error = nullptr);

  platform::Path root() const { return tasks_dir_; }
  platform::Path task_path(const std::string& id) const;

  // CRUD
  std::optional<Task> get_task(const std::string& id,
                               std::string* error = nullptr) const;
  std::vector<Task> list_tasks(std::string* error = nullptr) const;
  Task create_task(Task task, std::string* error = nullptr);
  bool update_task(const Task& task, std::string* error = nullptr);
  bool delete_task(const std::string& id, std::string* error = nullptr);

  // Dependency graph
  bool add_dependency(const std::string& id, const std::string& dependency,
                      std::string* error = nullptr);
  bool remove_dependency(const std::string& id, const std::string& dependency,
                         std::string* error = nullptr);
  bool would_create_cycle(const std::string& id,
                          const std::string& dependency) const;
  bool has_cycle(std::vector<std::string>* cycle = nullptr) const;
  bool all_dependencies_done(const Task& task,
                             std::string* error = nullptr) const;
  std::vector<std::string> ready_task_ids(std::string* error = nullptr) const;

  // Status / lifecycle
  bool set_status(const std::string& id, TaskStatus status,
                  std::string* error = nullptr, const std::string& actor = {},
                  const std::string& reason = {});
  bool complete_task(const std::string& id, const std::string& actor,
                     const std::string& reason, std::string* error = nullptr);
  bool take_over(const std::string& id, const std::string& actor,
                 const std::string& reason, std::string* error = nullptr);

  // Escalation
  Escalation create_escalation(const std::string& task_id, std::string question,
                               std::string guidance,
                               std::vector<std::string> expect,
                               nlohmann::json context = nlohmann::json::object(),
                               std::string* error = nullptr);
  bool answer_escalation(const std::string& escalation_id, std::string answer,
                         std::string rationale, std::string* error = nullptr);
  std::optional<Escalation> get_escalation(const std::string& id,
                                           std::string* error = nullptr) const;
  std::vector<Escalation> list_escalations(std::string* error = nullptr) const;

  // Triage
  TriageCard create_triage(const std::string& task_id, std::string failure_class,
                           std::string detail,
                           std::vector<std::string> recommendations = {},
                           std::string* error = nullptr);
  std::vector<TriageCard> list_triage(std::string* error = nullptr) const;

  // Import / export
  ImportResult import_markdown(std::string_view markdown, bool overwrite = false,
                               std::string* error = nullptr);

  std::vector<Event> read_events(std::string* error = nullptr) const;

 private:
  bool ensure_layout(std::string* error);
  bool write_task(const Task& task, std::string* error);
  bool write_index(std::string* error);
  bool append_event(const Event& event, std::string* error);
  bool append_event(const std::string& type, const std::string& task_id,
                    const std::string& from, const std::string& to,
                    const std::string& actor, const std::string& reason,
                    const nlohmann::json& data, std::string* error);
  std::map<std::string, Task> load_all(std::string* error) const;
  std::vector<std::string> unblock_successors(const std::string& completed_id,
                                              std::string* error);
  void block_dependents_locked(std::map<std::string, Task>& tasks,
                               const std::string& failed_id,
                               std::vector<std::string>* newly_blocked);

  platform::Path data_dir_;
  platform::Path tasks_dir_;
  platform::Path index_path_;
  platform::Path events_path_;
  platform::Path escalations_dir_;
  platform::Path triage_dir_;
};

std::string now_iso8601();
std::string sanitize_id(std::string_view id);

}  // namespace kantoku::task
