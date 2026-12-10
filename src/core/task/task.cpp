#include "core/task/task.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <ctime>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <system_error>

namespace kantoku::task {
namespace {

using platform::Path;

std::string read_file(const Path& path, bool* ok) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (ok) {
      *ok = false;
    }
    return {};
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (ok) {
    *ok = true;
  }
  return buffer.str();
}

bool write_file(const Path& path, std::string_view contents, std::string* error) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    if (error) {
      *error = "unable to open for writing: " + platform::path_to_utf8(path);
    }
    return false;
  }
  out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!out.good()) {
    if (error) {
      *error = "unable to write: " + platform::path_to_utf8(path);
    }
    return false;
  }
  return true;
}

std::string trim(std::string_view value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::string to_lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

std::vector<std::string> split_list(std::string_view text) {
  std::vector<std::string> out;
  std::string current;
  auto flush = [&]() {
    const std::string item = trim(current);
    if (!item.empty()) {
      out.push_back(item);
    }
    current.clear();
  };
  for (char c : text) {
    if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c)) != 0) {
      flush();
    } else {
      current.push_back(c);
    }
  }
  flush();
  return out;
}

bool contains(const std::vector<std::string>& values, const std::string& value) {
  return std::find(values.begin(), values.end(), value) != values.end();
}

bool has_cycle_impl(const std::map<std::string, Task>& tasks,
                    std::vector<std::string>* cycle) {
  enum class Color { White, Gray, Black };
  std::map<std::string, Color> colors;
  for (const auto& [id, _] : tasks) {
    colors[id] = Color::White;
  }

  std::vector<std::string> stack;
  std::function<bool(const std::string&)> visit = [&](const std::string& id) {
    auto color = colors.find(id);
    if (color == colors.end()) {
      return false;
    }
    if (color->second == Color::Gray) {
      if (cycle) {
        *cycle = stack;
        cycle->push_back(id);
      }
      return true;
    }
    if (color->second == Color::Black) {
      return false;
    }
    color->second = Color::Gray;
    stack.push_back(id);
    auto it = tasks.find(id);
    if (it != tasks.end()) {
      for (const auto& dependency : it->second.depends_on) {
        if (visit(dependency)) {
          return true;
        }
      }
    }
    stack.pop_back();
    color->second = Color::Black;
    return false;
  };

  for (const auto& [id, _] : tasks) {
    if (colors[id] == Color::White && visit(id)) {
      return true;
    }
  }
  return false;
}

bool would_create_cycle_impl(const std::map<std::string, Task>& tasks,
                             const std::string& id,
                             const std::string& dependency) {
  if (id == dependency) {
    return true;
  }
  std::set<std::string> visited;
  std::vector<std::string> stack{dependency};
  while (!stack.empty()) {
    const std::string current = stack.back();
    stack.pop_back();
    if (current == id) {
      return true;
    }
    if (!visited.insert(current).second) {
      continue;
    }
    auto it = tasks.find(current);
    if (it == tasks.end()) {
      continue;
    }
    for (const auto& next : it->second.depends_on) {
      stack.push_back(next);
    }
  }
  return false;
}

bool parent_would_cycle(const std::map<std::string, Task>& tasks,
                        const std::string& id,
                        const std::string& parent) {
  if (id == parent) {
    return true;
  }
  std::set<std::string> seen{id};
  std::string cursor = parent;
  while (!cursor.empty()) {
    if (!seen.insert(cursor).second) {
      return true;
    }
    auto it = tasks.find(cursor);
    if (it == tasks.end() || !it->second.parent_id.has_value()) {
      break;
    }
    cursor = *it->second.parent_id;
  }
  return false;
}

void erase_known_keys(nlohmann::json& json) {
  static const char* kKnown[] = {
      "id",      "projectId", "parentId",  "title",    "status",
      "priority", "dependsOn", "labels",    "linkedSessions", "backend",
      "spec",    "success",   "execution", "artifacts", "notes",
      "createdAt", "updatedAt"};
  for (const char* key : kKnown) {
    json.erase(key);
  }
}

}  // namespace

std::string now_iso8601() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return buffer;
}

std::string sanitize_id(std::string_view id) {
  std::string out;
  out.reserve(id.size());
  for (char c : id) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) != 0 || c == '-' || c == '_' || c == '.') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty()) {
    out = "_";
  }
  return out;
}

std::string_view to_string(TaskStatus status) {
  switch (status) {
    case TaskStatus::Draft:
      return "draft";
    case TaskStatus::Ready:
      return "ready";
    case TaskStatus::Queued:
      return "queued";
    case TaskStatus::Running:
      return "running";
    case TaskStatus::Verifying:
      return "verifying";
    case TaskStatus::Done:
      return "done";
    case TaskStatus::Blocked:
      return "blocked";
    case TaskStatus::WaitingDecision:
      return "waiting_decision";
    case TaskStatus::Paused:
      return "paused";
    case TaskStatus::Failed:
      return "failed";
    case TaskStatus::Cancelled:
      return "cancelled";
  }
  return "draft";
}

std::optional<TaskStatus> parse_status(std::string_view text) {
  const std::string lowered = to_lower(std::string(text));
  if (lowered == "draft") return TaskStatus::Draft;
  if (lowered == "ready") return TaskStatus::Ready;
  if (lowered == "queued") return TaskStatus::Queued;
  if (lowered == "running") return TaskStatus::Running;
  if (lowered == "verifying") return TaskStatus::Verifying;
  if (lowered == "done") return TaskStatus::Done;
  if (lowered == "blocked") return TaskStatus::Blocked;
  if (lowered == "waiting_decision") return TaskStatus::WaitingDecision;
  if (lowered == "paused") return TaskStatus::Paused;
  if (lowered == "failed") return TaskStatus::Failed;
  if (lowered == "cancelled" || lowered == "canceled") return TaskStatus::Cancelled;
  return std::nullopt;
}

bool is_terminal(TaskStatus status) {
  return status == TaskStatus::Done || status == TaskStatus::Cancelled;
}

bool is_valid_transition(TaskStatus from, TaskStatus to) {
  if (from == to) {
    return true;
  }
  if (to == TaskStatus::Cancelled) {
    return true;
  }
  if (to == TaskStatus::Done) {
    return from != TaskStatus::Cancelled;
  }
  switch (from) {
    case TaskStatus::Draft:
      return to == TaskStatus::Ready || to == TaskStatus::Queued ||
             to == TaskStatus::Blocked || to == TaskStatus::Paused ||
             to == TaskStatus::WaitingDecision;
    case TaskStatus::Ready:
      return to == TaskStatus::Queued || to == TaskStatus::Running ||
             to == TaskStatus::Blocked || to == TaskStatus::Paused ||
             to == TaskStatus::WaitingDecision;
    case TaskStatus::Queued:
      return to == TaskStatus::Running || to == TaskStatus::Ready ||
             to == TaskStatus::Blocked || to == TaskStatus::Paused ||
             to == TaskStatus::WaitingDecision;
    case TaskStatus::Running:
      return to == TaskStatus::Verifying || to == TaskStatus::Failed ||
             to == TaskStatus::Blocked || to == TaskStatus::Paused ||
             to == TaskStatus::WaitingDecision;
    case TaskStatus::Verifying:
      return to == TaskStatus::Failed || to == TaskStatus::Blocked ||
             to == TaskStatus::Paused || to == TaskStatus::WaitingDecision;
    case TaskStatus::Blocked:
      return to == TaskStatus::Ready || to == TaskStatus::Queued ||
             to == TaskStatus::Draft || to == TaskStatus::Paused;
    case TaskStatus::WaitingDecision:
      return to == TaskStatus::Ready || to == TaskStatus::Running ||
             to == TaskStatus::Paused || to == TaskStatus::Failed;
    case TaskStatus::Paused:
      return to == TaskStatus::Ready || to == TaskStatus::Queued ||
             to == TaskStatus::Running || to == TaskStatus::Blocked;
    case TaskStatus::Failed:
      return to == TaskStatus::Ready || to == TaskStatus::Queued ||
             to == TaskStatus::Blocked || to == TaskStatus::Paused;
    case TaskStatus::Done:
    case TaskStatus::Cancelled:
      return to == TaskStatus::Ready || to == TaskStatus::Draft;
  }
  return false;
}

nlohmann::json task_to_json(const Task& task) {
  nlohmann::json json =
      task.extra.is_object() ? task.extra : nlohmann::json::object();
  json["id"] = task.id;
  json["projectId"] =
      task.project_id.has_value() ? nlohmann::json(*task.project_id)
                                  : nlohmann::json(nullptr);
  json["parentId"] = task.parent_id.has_value()
                         ? nlohmann::json(*task.parent_id)
                         : nlohmann::json(nullptr);
  json["title"] = task.title;
  json["status"] = std::string(to_string(task.status));
  json["priority"] = task.priority;
  json["dependsOn"] = task.depends_on;
  json["labels"] = task.labels;
  json["linkedSessions"] = task.linked_sessions;
  json["backend"] = task.backend;
  json["spec"] = task.spec;

  nlohmann::json success = nlohmann::json::object();
  if (task.success.exit_code.has_value()) {
    success["exitCode"] = *task.success.exit_code;
  }
  if (!task.success.files_newer.empty()) {
    success["filesNewer"] = task.success.files_newer;
  }
  if (task.success.output_regex.has_value()) {
    success["outputRegex"] = *task.success.output_regex;
  }
  if (task.success.output_schema.has_value()) {
    success["outputSchema"] = *task.success.output_schema;
  }
  json["success"] = std::move(success);

  json["execution"] = task.execution;
  json["artifacts"] = task.artifacts;
  json["notes"] = task.notes;
  json["createdAt"] = task.created_at;
  json["updatedAt"] = task.updated_at;
  return json;
}

Task task_from_json(const nlohmann::json& json) {
  Task task;
  if (!json.is_object()) {
    return task;
  }
  if (json.contains("id") && json["id"].is_string()) {
    task.id = json["id"].get<std::string>();
  }
  if (json.contains("projectId") && json["projectId"].is_string()) {
    task.project_id = json["projectId"].get<std::string>();
  }
  if (json.contains("parentId") && json["parentId"].is_string()) {
    task.parent_id = json["parentId"].get<std::string>();
  }
  if (json.contains("title") && json["title"].is_string()) {
    task.title = json["title"].get<std::string>();
  }
  if (json.contains("status") && json["status"].is_string()) {
    task.status =
        parse_status(json["status"].get<std::string>()).value_or(TaskStatus::Draft);
  }
  if (json.contains("priority") && json["priority"].is_number_integer()) {
    task.priority = json["priority"].get<int>();
  }
  auto read_string_array = [&](const char* key, std::vector<std::string>& out) {
    if (json.contains(key) && json[key].is_array()) {
      for (const auto& item : json[key]) {
        if (item.is_string()) {
          out.push_back(item.get<std::string>());
        }
      }
    }
  };
  read_string_array("dependsOn", task.depends_on);
  read_string_array("labels", task.labels);
  read_string_array("linkedSessions", task.linked_sessions);
  read_string_array("notes", task.notes);

  if (json.contains("backend") && json["backend"].is_object()) {
    task.backend = json["backend"];
  }
  if (json.contains("spec") && json["spec"].is_object()) {
    task.spec = json["spec"];
  }
  if (json.contains("execution") && json["execution"].is_object()) {
    task.execution = json["execution"];
  }
  if (json.contains("artifacts") && json["artifacts"].is_object()) {
    task.artifacts = json["artifacts"];
  }
  if (json.contains("success") && json["success"].is_object()) {
    const auto& success = json["success"];
    if (success.contains("exitCode") && success["exitCode"].is_number_integer()) {
      task.success.exit_code = success["exitCode"].get<int>();
    }
    if (success.contains("filesNewer") && success["filesNewer"].is_array()) {
      for (const auto& item : success["filesNewer"]) {
        if (item.is_string()) {
          task.success.files_newer.push_back(item.get<std::string>());
        }
      }
    }
    if (success.contains("outputRegex") && success["outputRegex"].is_string()) {
      task.success.output_regex = success["outputRegex"].get<std::string>();
    }
    if (success.contains("outputSchema") && !success["outputSchema"].is_null()) {
      task.success.output_schema = success["outputSchema"];
    }
  }
  if (json.contains("createdAt") && json["createdAt"].is_string()) {
    task.created_at = json["createdAt"].get<std::string>();
  }
  if (json.contains("updatedAt") && json["updatedAt"].is_string()) {
    task.updated_at = json["updatedAt"].get<std::string>();
  }

  task.extra = json;
  erase_known_keys(task.extra);
  return task;
}

nlohmann::json Event::to_json() const {
  nlohmann::json json = nlohmann::json::object();
  json["ts"] = timestamp;
  json["type"] = type;
  if (!task_id.empty()) {
    json["taskId"] = task_id;
  }
  if (!from.empty()) {
    json["from"] = from;
  }
  if (!to.empty()) {
    json["to"] = to;
  }
  if (!actor.empty()) {
    json["actor"] = actor;
  }
  if (!reason.empty()) {
    json["reason"] = reason;
  }
  if (!data.empty()) {
    json["data"] = data;
  }
  return json;
}

Event Event::from_json(const nlohmann::json& json) {
  Event event;
  if (!json.is_object()) {
    return event;
  }
  auto get = [&](const char* key) -> std::string {
    if (json.contains(key) && json[key].is_string()) {
      return json[key].get<std::string>();
    }
    return {};
  };
  event.timestamp = get("ts");
  event.type = get("type");
  event.task_id = get("taskId");
  event.from = get("from");
  event.to = get("to");
  event.actor = get("actor");
  event.reason = get("reason");
  if (json.contains("data")) {
    event.data = json["data"];
  }
  return event;
}

nlohmann::json escalation_to_json(const Escalation& escalation) {
  nlohmann::json json = nlohmann::json::object();
  json["id"] = escalation.id;
  json["taskId"] = escalation.task_id;
  json["question"] = escalation.question;
  json["guidance"] = escalation.guidance;
  json["expect"] = escalation.expect;
  json["context"] = escalation.context;
  json["answer"] = escalation.answer;
  json["rationale"] = escalation.rationale;
  json["status"] = escalation.status;
  json["answered"] = escalation.answered;
  json["createdAt"] = escalation.created_at;
  json["answeredAt"] = escalation.answered_at;
  return json;
}

Escalation escalation_from_json(const nlohmann::json& json) {
  Escalation escalation;
  if (!json.is_object()) {
    return escalation;
  }
  auto get = [&](const char* key) -> std::string {
    if (json.contains(key) && json[key].is_string()) {
      return json[key].get<std::string>();
    }
    return {};
  };
  escalation.id = get("id");
  escalation.task_id = get("taskId");
  escalation.question = get("question");
  escalation.guidance = get("guidance");
  if (json.contains("expect") && json["expect"].is_array()) {
    for (const auto& item : json["expect"]) {
      if (item.is_string()) {
        escalation.expect.push_back(item.get<std::string>());
      }
    }
  }
  if (json.contains("context")) {
    escalation.context = json["context"];
  }
  escalation.answer = get("answer");
  escalation.rationale = get("rationale");
  escalation.status = get("status");
  if (json.contains("answered") && json["answered"].is_boolean()) {
    escalation.answered = json["answered"].get<bool>();
  }
  escalation.created_at = get("createdAt");
  escalation.answered_at = get("answeredAt");
  return escalation;
}

nlohmann::json triage_to_json(const TriageCard& card) {
  nlohmann::json json = nlohmann::json::object();
  json["id"] = card.id;
  json["taskId"] = card.task_id;
  json["failureClass"] = card.failure_class;
  json["detail"] = card.detail;
  json["recommendations"] = card.recommendations;
  json["createdAt"] = card.created_at;
  return json;
}

TriageCard triage_from_json(const nlohmann::json& json) {
  TriageCard card;
  if (!json.is_object()) {
    return card;
  }
  auto get = [&](const char* key) -> std::string {
    if (json.contains(key) && json[key].is_string()) {
      return json[key].get<std::string>();
    }
    return {};
  };
  card.id = get("id");
  card.task_id = get("taskId");
  card.failure_class = get("failureClass");
  card.detail = get("detail");
  if (json.contains("recommendations") && json["recommendations"].is_array()) {
    for (const auto& item : json["recommendations"]) {
      if (item.is_string()) {
        card.recommendations.push_back(item.get<std::string>());
      }
    }
  }
  card.created_at = get("createdAt");
  return card;
}

TaskStore::TaskStore(platform::Path data_dir, std::string subdir)
    : data_dir_(std::move(data_dir)),
      tasks_dir_(data_dir_ / std::filesystem::path(std::move(subdir))),
      index_path_(tasks_dir_ / "index.json"),
      events_path_(tasks_dir_ / "events.jsonl"),
      escalations_dir_(tasks_dir_ / "escalations"),
      triage_dir_(tasks_dir_ / "triage") {}

bool TaskStore::initialize(std::string* error) {
  return ensure_layout(error);
}

bool TaskStore::ensure_layout(std::string* error) {
  if (!platform::ensure_directory(tasks_dir_)) {
    if (error) {
      *error = "unable to create task directory: " +
               platform::path_to_utf8(tasks_dir_);
    }
    return false;
  }
  platform::ensure_directory(escalations_dir_);
  platform::ensure_directory(triage_dir_);
  if (!platform::path_exists(events_path_)) {
    std::string ignored;
    write_file(events_path_, "", &ignored);
  }
  if (!platform::path_exists(index_path_)) {
    if (!write_index(error)) {
      return false;
    }
  }
  return true;
}

Path TaskStore::task_path(const std::string& id) const {
  return tasks_dir_ / (sanitize_id(id) + ".json");
}

std::map<std::string, Task> TaskStore::load_all(std::string* error) const {
  std::map<std::string, Task> tasks;
  std::error_code ec;
  if (!std::filesystem::exists(tasks_dir_, ec)) {
    return tasks;
  }
  std::string first_error;
  for (const auto& entry :
       std::filesystem::directory_iterator(tasks_dir_, ec)) {
    if (ec) {
      break;
    }
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    const Path& path = entry.path();
    if (path.extension() != L".json") {
      continue;
    }
    if (to_lower(platform::path_to_utf8(path.filename())) == "index.json") {
      continue;
    }
    bool ok = false;
    const std::string text = read_file(path, &ok);
    if (!ok) {
      if (first_error.empty()) {
        first_error = "unable to read " + platform::path_to_utf8(path);
      }
      continue;
    }
    nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
      if (first_error.empty()) {
        first_error = "invalid task json: " + platform::path_to_utf8(path);
      }
      continue;
    }
    Task task = task_from_json(json);
    if (task.id.empty()) {
      task.id = platform::path_to_utf8(path.stem());
    }
    tasks[task.id] = std::move(task);
  }
  if (!first_error.empty() && error) {
    *error = first_error;
  }
  return tasks;
}

std::optional<Task> TaskStore::get_task(const std::string& id,
                                        std::string* error) const {
  const Path path = task_path(id);
  if (!platform::path_exists(path)) {
    if (error) {
      *error = "task not found: " + id;
    }
    return std::nullopt;
  }
  bool ok = false;
  const std::string text = read_file(path, &ok);
  if (!ok) {
    if (error) {
      *error = "unable to read task: " + id;
    }
    return std::nullopt;
  }
  nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
  if (json.is_discarded() || !json.is_object()) {
    if (error) {
      *error = "invalid task json: " + id;
    }
    return std::nullopt;
  }
  return task_from_json(json);
}

std::vector<Task> TaskStore::list_tasks(std::string* error) const {
  auto tasks = load_all(error);
  std::vector<Task> out;
  out.reserve(tasks.size());
  for (auto& [_, task] : tasks) {
    out.push_back(std::move(task));
  }
  std::sort(out.begin(), out.end(), [](const Task& a, const Task& b) {
    if (a.priority != b.priority) {
      return a.priority > b.priority;
    }
    return a.id < b.id;
  });
  return out;
}

bool TaskStore::write_task(const Task& task, std::string* error) {
  return write_file(task_path(task.id), task_to_json(task).dump(2) + "\n",
                    error);
}

Task TaskStore::create_task(Task task, std::string* error) {
  std::string local_error;
  if (!ensure_layout(&local_error)) {
    if (error) *error = local_error;
    return {};
  }
  if (task.id.empty()) {
    if (error) *error = "task id must not be empty";
    return {};
  }
  if (platform::path_exists(task_path(task.id))) {
    if (error) *error = "task already exists: " + task.id;
    return {};
  }

  auto tasks = load_all(nullptr);
  for (const auto& dependency : task.depends_on) {
    if (dependency == task.id) {
      if (error) *error = "task cannot depend on itself: " + task.id;
      return {};
    }
    if (would_create_cycle_impl(tasks, task.id, dependency)) {
      if (error) {
        *error = "dependency would create a cycle: " + task.id + " -> " +
                 dependency;
      }
      return {};
    }
  }
  if (task.parent_id.has_value()) {
    if (*task.parent_id == task.id) {
      if (error) *error = "task cannot be its own parent: " + task.id;
      return {};
    }
    if (parent_would_cycle(tasks, task.id, *task.parent_id)) {
      if (error) *error = "parent hierarchy would create a cycle";
      return {};
    }
  }

  const std::string now = now_iso8601();
  if (task.created_at.empty()) {
    task.created_at = now;
  }
  task.updated_at = now;

  if (!write_task(task, &local_error)) {
    if (error) *error = local_error;
    return {};
  }
  append_event("created", task.id, "", std::string(to_string(task.status)), "",
               "", task_to_json(task), nullptr);
  write_index(nullptr);
  return task;
}

bool TaskStore::update_task(const Task& task, std::string* error) {
  std::string local_error;
  if (task.id.empty()) {
    if (error) *error = "task id must not be empty";
    return false;
  }
  if (!platform::path_exists(task_path(task.id))) {
    if (error) *error = "task not found: " + task.id;
    return false;
  }
  auto tasks = load_all(nullptr);
  Task updated = task;
  for (const auto& dependency : updated.depends_on) {
    if (dependency == updated.id) {
      if (error) *error = "task cannot depend on itself: " + updated.id;
      return false;
    }
    tasks.erase(updated.id);
    if (would_create_cycle_impl(tasks, updated.id, dependency)) {
      if (error) {
        *error = "dependency would create a cycle: " + updated.id + " -> " +
                 dependency;
      }
      return false;
    }
  }
  if (updated.parent_id.has_value()) {
    if (*updated.parent_id == updated.id) {
      if (error) *error = "task cannot be its own parent: " + updated.id;
      return false;
    }
    if (parent_would_cycle(tasks, updated.id, *updated.parent_id)) {
      if (error) *error = "parent hierarchy would create a cycle";
      return false;
    }
  }
  if (updated.created_at.empty()) {
    auto existing = get_task(updated.id, nullptr);
    if (existing.has_value()) {
      updated.created_at = existing->created_at;
    }
  }
  updated.updated_at = now_iso8601();
  if (!write_task(updated, &local_error)) {
    if (error) *error = local_error;
    return false;
  }
  append_event("updated", updated.id, "", std::string(to_string(updated.status)),
               "", "", task_to_json(updated), nullptr);
  write_index(nullptr);
  return true;
}

bool TaskStore::delete_task(const std::string& id, std::string* error) {
  const Path path = task_path(id);
  if (!platform::path_exists(path)) {
    if (error) *error = "task not found: " + id;
    return false;
  }
  std::error_code ec;
  std::filesystem::remove(path, ec);
  if (ec) {
    if (error) *error = "unable to remove task: " + id;
    return false;
  }
  append_event("deleted", id, "", "", "", "", nlohmann::json::object(), nullptr);
  write_index(nullptr);
  return true;
}

bool TaskStore::write_index(std::string* error) {
  auto tasks = load_all(nullptr);
  nlohmann::json index = nlohmann::json::object();
  index["version"] = 1;
  nlohmann::json items = nlohmann::json::array();
  for (const auto& [id, task] : tasks) {
    nlohmann::json item = nlohmann::json::object();
    item["id"] = task.id;
    item["title"] = task.title;
    item["status"] = std::string(to_string(task.status));
    item["priority"] = task.priority;
    item["parentId"] = task.parent_id.has_value()
                           ? nlohmann::json(*task.parent_id)
                           : nlohmann::json(nullptr);
    item["dependsOn"] = task.depends_on;
    item["updatedAt"] = task.updated_at;
    items.push_back(std::move(item));
  }
  index["tasks"] = std::move(items);
  return write_file(index_path_, index.dump(2) + "\n", error);
}

bool TaskStore::append_event(const std::string& type, const std::string& task_id,
                             const std::string& from, const std::string& to,
                             const std::string& actor, const std::string& reason,
                             const nlohmann::json& data, std::string* error) {
  Event event;
  event.timestamp = now_iso8601();
  event.type = type;
  event.task_id = task_id;
  event.from = from;
  event.to = to;
  event.actor = actor;
  event.reason = reason;
  event.data = data;
  if (!append_event(event, error)) {
    return false;
  }
  return true;
}

bool TaskStore::append_event(const Event& event, std::string* error) {
  std::error_code ec;
  std::filesystem::create_directories(tasks_dir_, ec);
  std::ofstream out(events_path_, std::ios::binary | std::ios::app);
  if (!out) {
    if (error) {
      *error = "unable to append event log: " +
               platform::path_to_utf8(events_path_);
    }
    return false;
  }
  out << event.to_json().dump() << "\n";
  if (!out.good()) {
    if (error) {
      *error = "unable to append event log";
    }
    return false;
  }
  return true;
}

std::vector<Event> TaskStore::read_events(std::string* error) const {
  std::vector<Event> events;
  bool ok = false;
  const std::string text = read_file(events_path_, &ok);
  if (!ok) {
    if (error) *error = "unable to read events";
    return events;
  }
  std::istringstream stream(text);
  std::string line;
  while (std::getline(stream, line)) {
    if (trim(line).empty()) {
      continue;
    }
    nlohmann::json json = nlohmann::json::parse(line, nullptr, false);
    if (!json.is_discarded() && json.is_object()) {
      events.push_back(Event::from_json(json));
    }
  }
  return events;
}

bool TaskStore::would_create_cycle(const std::string& id,
                                   const std::string& dependency) const {
  auto tasks = load_all(nullptr);
  return would_create_cycle_impl(tasks, id, dependency);
}

bool TaskStore::has_cycle(std::vector<std::string>* cycle) const {
  auto tasks = load_all(nullptr);
  std::vector<std::string> found;
  if (!has_cycle_impl(tasks, &found)) {
    return false;
  }
  if (cycle) {
    *cycle = std::move(found);
  }
  return true;
}

bool TaskStore::add_dependency(const std::string& id,
                               const std::string& dependency,
                               std::string* error) {
  auto task = get_task(id, error);
  if (!task.has_value()) {
    return false;
  }
  if (dependency == id) {
    if (error) *error = "task cannot depend on itself: " + id;
    return false;
  }
  if (contains(task->depends_on, dependency)) {
    return true;
  }
  auto tasks = load_all(nullptr);
  if (would_create_cycle_impl(tasks, id, dependency)) {
    if (error) {
      *error = "dependency would create a cycle: " + id + " -> " + dependency;
    }
    return false;
  }
  task->depends_on.push_back(dependency);
  task->updated_at = now_iso8601();
  if (!write_task(*task, error)) {
    return false;
  }
  append_event("dependency_added", id, "", "", "", dependency,
               {{"dependency", dependency}}, nullptr);
  write_index(nullptr);
  return true;
}

bool TaskStore::remove_dependency(const std::string& id,
                                  const std::string& dependency,
                                  std::string* error) {
  auto task = get_task(id, error);
  if (!task.has_value()) {
    return false;
  }
  auto before = task->depends_on.size();
  task->depends_on.erase(
      std::remove(task->depends_on.begin(), task->depends_on.end(), dependency),
      task->depends_on.end());
  if (task->depends_on.size() == before) {
    return true;
  }
  task->updated_at = now_iso8601();
  if (!write_task(*task, error)) {
    return false;
  }
  append_event("dependency_removed", id, "", "", "", dependency,
               {{"dependency", dependency}}, nullptr);
  write_index(nullptr);
  return true;
}

bool TaskStore::all_dependencies_done(const Task& task,
                                      std::string* error) const {
  auto tasks = load_all(nullptr);
  for (const auto& dependency : task.depends_on) {
    auto it = tasks.find(dependency);
    if (it == tasks.end()) {
      if (error) *error = "unknown dependency: " + dependency;
      return false;
    }
    if (it->second.status != TaskStatus::Done) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> TaskStore::ready_task_ids(std::string* error) const {
  auto tasks = load_all(error);
  std::vector<std::string> ready;
  for (const auto& [id, task] : tasks) {
    if (task.status != TaskStatus::Draft && task.status != TaskStatus::Ready &&
        task.status != TaskStatus::Blocked &&
        task.status != TaskStatus::Queued) {
      continue;
    }
    bool deps_done = true;
    for (const auto& dependency : task.depends_on) {
      auto it = tasks.find(dependency);
      if (it == tasks.end() || it->second.status != TaskStatus::Done) {
        deps_done = false;
        break;
      }
    }
    if (deps_done) {
      ready.push_back(id);
    }
  }
  std::sort(ready.begin(), ready.end(), [&](const std::string& a,
                                            const std::string& b) {
    const auto& ta = tasks.at(a);
    const auto& tb = tasks.at(b);
    if (ta.priority != tb.priority) {
      return ta.priority > tb.priority;
    }
    return ta.id < tb.id;
  });
  return ready;
}

std::vector<std::string> TaskStore::unblock_successors(
    const std::string& completed_id, std::string* error) {
  auto tasks = load_all(error);
  std::vector<std::string> unblocked;
  for (auto& [id, task] : tasks) {
    if (task.status != TaskStatus::Blocked) {
      continue;
    }
    if (!contains(task.depends_on, completed_id)) {
      continue;
    }
    bool deps_done = true;
    for (const auto& dependency : task.depends_on) {
      auto it = tasks.find(dependency);
      if (it == tasks.end() || it->second.status != TaskStatus::Done) {
        deps_done = false;
        break;
      }
    }
    if (!deps_done) {
      continue;
    }
    const std::string from = std::string(to_string(task.status));
    task.status = TaskStatus::Ready;
    task.updated_at = now_iso8601();
    std::string write_error;
    if (write_task(task, &write_error)) {
      append_event("status_changed", id, from,
                   std::string(to_string(TaskStatus::Ready)), "system",
                   "dependency resolved",
                   {{"dependency", completed_id}}, nullptr);
      unblocked.push_back(id);
    } else if (error && error->empty()) {
      *error = write_error;
    }
  }
  if (!unblocked.empty()) {
    write_index(nullptr);
  }
  return unblocked;
}

void TaskStore::block_dependents_locked(
    std::map<std::string, Task>& tasks, const std::string& failed_id,
    std::vector<std::string>* newly_blocked) {
  for (auto& [id, task] : tasks) {
    if (task.status == TaskStatus::Done ||
        task.status == TaskStatus::Cancelled ||
        task.status == TaskStatus::Blocked ||
        task.status == TaskStatus::Running) {
      continue;
    }
    if (!contains(task.depends_on, failed_id)) {
      continue;
    }
    task.status = TaskStatus::Blocked;
    task.updated_at = now_iso8601();
    std::string ignored;
    write_task(task, &ignored);
    if (newly_blocked) {
      newly_blocked->push_back(id);
    }
  }
}

bool TaskStore::set_status(const std::string& id, TaskStatus status,
                           std::string* error, const std::string& actor,
                           const std::string& reason) {
  auto task = get_task(id, error);
  if (!task.has_value()) {
    return false;
  }
  const TaskStatus previous = task->status;
  if (!is_valid_transition(previous, status)) {
    if (error) {
      *error = "invalid status transition: " +
               std::string(to_string(previous)) + " -> " +
               std::string(to_string(status));
    }
    return false;
  }
  task->status = status;
  task->updated_at = now_iso8601();
  if (!write_task(*task, error)) {
    return false;
  }
  append_event("status_changed", id, std::string(to_string(previous)),
               std::string(to_string(status)), actor, reason,
               nlohmann::json::object(), nullptr);

  if (status == TaskStatus::Done) {
    unblock_successors(id, nullptr);
  } else if (status == TaskStatus::Failed ||
             status == TaskStatus::Cancelled) {
    auto tasks = load_all(nullptr);
    std::vector<std::string> newly_blocked;
    block_dependents_locked(tasks, id, &newly_blocked);
    for (const auto& blocked_id : newly_blocked) {
      append_event("status_changed", blocked_id, "", "blocked", actor,
                   "dependency failed", {{"dependency", id}}, nullptr);
    }
    if (!newly_blocked.empty()) {
      write_index(nullptr);
    }
  }
  write_index(nullptr);
  return true;
}

bool TaskStore::complete_task(const std::string& id, const std::string& actor,
                              const std::string& reason, std::string* error) {
  auto task = get_task(id, error);
  if (!task.has_value()) {
    return false;
  }
  const TaskStatus previous = task->status;
  if (previous == TaskStatus::Cancelled) {
    if (error) *error = "cannot complete a cancelled task: " + id;
    return false;
  }
  task->status = TaskStatus::Done;
  task->updated_at = now_iso8601();
  if (!write_task(*task, error)) {
    return false;
  }
  append_event("completed", id, std::string(to_string(previous)), "done", actor,
               reason, nlohmann::json::object(), nullptr);
  unblock_successors(id, nullptr);
  write_index(nullptr);
  return true;
}

bool TaskStore::take_over(const std::string& id, const std::string& actor,
                          const std::string& reason, std::string* error) {
  auto task = get_task(id, error);
  if (!task.has_value()) {
    return false;
  }
  if (task->status == TaskStatus::Cancelled) {
    if (error) *error = "cannot take over a cancelled task: " + id;
    return false;
  }
  const TaskStatus previous = task->status;
  task->status = TaskStatus::Done;
  task->updated_at = now_iso8601();
  if (!write_task(*task, error)) {
    return false;
  }
  append_event("takeover", id, std::string(to_string(previous)), "done", actor,
               reason, {{"manual", true}}, nullptr);
  unblock_successors(id, nullptr);
  write_index(nullptr);
  return true;
}

Escalation TaskStore::create_escalation(const std::string& task_id,
                                        std::string question,
                                        std::string guidance,
                                        std::vector<std::string> expect,
                                        nlohmann::json context,
                                        std::string* error) {
  std::string local_error;
  if (!ensure_layout(&local_error)) {
    if (error) *error = local_error;
    return {};
  }
  auto task = get_task(task_id, error);
  if (!task.has_value()) {
    return {};
  }
  if (question.empty()) {
    if (error) *error = "escalation question must not be empty";
    return {};
  }
  Escalation escalation;
  escalation.task_id = task_id;
  escalation.question = std::move(question);
  escalation.guidance = std::move(guidance);
  escalation.expect = std::move(expect);
  escalation.context = std::move(context);
  escalation.status = "open";
  escalation.created_at = now_iso8601();

  std::size_t serial = 1;
  while (true) {
    escalation.id = "E-" + std::to_string(serial);
    if (!platform::path_exists(escalations_dir_ / (escalation.id + ".json"))) {
      break;
    }
    ++serial;
  }

  if (!set_status(task_id, TaskStatus::WaitingDecision, error, "supervisor",
                  "escalation " + escalation.id)) {
    return {};
  }
  write_file(escalations_dir_ / (escalation.id + ".json"),
             escalation_to_json(escalation).dump(2) + "\n", &local_error);
  append_event("escalation_created", task_id, "", "waiting_decision", "supervisor",
               escalation.question, {{"escalationId", escalation.id},
                                     {"expect", escalation.expect}},
               nullptr);
  return escalation;
}

bool TaskStore::answer_escalation(const std::string& escalation_id,
                                  std::string answer, std::string rationale,
                                  std::string* error) {
  const Path path = escalations_dir_ / (sanitize_id(escalation_id) + ".json");
  if (!platform::path_exists(path)) {
    if (error) *error = "escalation not found: " + escalation_id;
    return false;
  }
  bool ok = false;
  const std::string text = read_file(path, &ok);
  nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
  if (!ok || json.is_discarded() || !json.is_object()) {
    if (error) *error = "invalid escalation: " + escalation_id;
    return false;
  }
  Escalation escalation = escalation_from_json(json);
  if (escalation.answered) {
    if (error) *error = "escalation already answered: " + escalation_id;
    return false;
  }
  if (trim(answer).empty()) {
    if (error) *error = "escalation answer must not be empty";
    return false;
  }
  if (trim(rationale).empty()) {
    if (error) *error = "escalation rationale is required";
    return false;
  }
  if (!escalation.expect.empty() && !contains(escalation.expect, answer)) {
    if (error) {
      *error = "answer is not one of the expected choices: " + answer;
    }
    return false;
  }
  escalation.answer = std::move(answer);
  escalation.rationale = std::move(rationale);
  escalation.answered = true;
  escalation.status = "answered";
  escalation.answered_at = now_iso8601();
  std::string local_error;
  if (!write_file(path, escalation_to_json(escalation).dump(2) + "\n",
                  &local_error)) {
    if (error) *error = local_error;
    return false;
  }
  append_event("escalation_answered", escalation.task_id, "waiting_decision",
               "ready", "user", escalation.rationale,
               {{"escalationId", escalation.id},
                {"answer", escalation.answer}},
               nullptr);

  auto task = get_task(escalation.task_id, nullptr);
  if (task.has_value() && task->status == TaskStatus::WaitingDecision) {
    set_status(escalation.task_id, TaskStatus::Ready, nullptr, "user",
               "escalation answered");
  }
  return true;
}

std::optional<Escalation> TaskStore::get_escalation(
    const std::string& id, std::string* error) const {
  const Path path = escalations_dir_ / (sanitize_id(id) + ".json");
  if (!platform::path_exists(path)) {
    if (error) *error = "escalation not found: " + id;
    return std::nullopt;
  }
  bool ok = false;
  const std::string text = read_file(path, &ok);
  nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
  if (!ok || json.is_discarded() || !json.is_object()) {
    if (error) *error = "invalid escalation: " + id;
    return std::nullopt;
  }
  return escalation_from_json(json);
}

std::vector<Escalation> TaskStore::list_escalations(std::string* error) const {
  std::vector<Escalation> escalations;
  std::error_code ec;
  if (!std::filesystem::exists(escalations_dir_, ec)) {
    return escalations;
  }
  for (const auto& entry :
       std::filesystem::directory_iterator(escalations_dir_, ec)) {
    if (ec || !entry.is_regular_file(ec)) {
      continue;
    }
    if (entry.path().extension() != L".json") {
      continue;
    }
    bool ok = false;
    const std::string text = read_file(entry.path(), &ok);
    nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
    if (ok && !json.is_discarded() && json.is_object()) {
      escalations.push_back(escalation_from_json(json));
    }
  }
  std::sort(escalations.begin(), escalations.end(),
            [](const Escalation& a, const Escalation& b) {
              return a.id < b.id;
            });
  return escalations;
}

TriageCard TaskStore::create_triage(const std::string& task_id,
                                    std::string failure_class, std::string detail,
                                    std::vector<std::string> recommendations,
                                    std::string* error) {
  std::string local_error;
  if (!ensure_layout(&local_error)) {
    if (error) *error = local_error;
    return {};
  }
  auto task = get_task(task_id, error);
  if (!task.has_value()) {
    return {};
  }
  if (failure_class.empty()) {
    failure_class = "unknown";
  }
  if (recommendations.empty()) {
    recommendations = default_recommendations(failure_class);
  }
  TriageCard card;
  card.task_id = task_id;
  card.failure_class = std::move(failure_class);
  card.detail = std::move(detail);
  card.recommendations = std::move(recommendations);
  card.created_at = now_iso8601();

  std::size_t serial = 1;
  while (true) {
    card.id = "TR-" + std::to_string(serial);
    if (!platform::path_exists(triage_dir_ / (card.id + ".json"))) {
      break;
    }
    ++serial;
  }
  if (!write_file(triage_dir_ / (card.id + ".json"),
                  triage_to_json(card).dump(2) + "\n", &local_error)) {
    if (error) *error = local_error;
    return {};
  }
  append_event("triage_created", task_id, "", "", "system", card.detail,
               {{"triageId", card.id},
                {"failureClass", card.failure_class},
                {"recommendations", card.recommendations}},
               nullptr);
  return card;
}

std::vector<TriageCard> TaskStore::list_triage(std::string* error) const {
  std::vector<TriageCard> cards;
  std::error_code ec;
  if (!std::filesystem::exists(triage_dir_, ec)) {
    return cards;
  }
  for (const auto& entry : std::filesystem::directory_iterator(triage_dir_, ec)) {
    if (ec || !entry.is_regular_file(ec)) {
      continue;
    }
    if (entry.path().extension() != L".json") {
      continue;
    }
    bool ok = false;
    const std::string text = read_file(entry.path(), &ok);
    nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
    if (ok && !json.is_discarded() && json.is_object()) {
      cards.push_back(triage_from_json(json));
    }
  }
  std::sort(cards.begin(), cards.end(),
            [](const TriageCard& a, const TriageCard& b) {
              return a.id < b.id;
            });
  return cards;
}

ImportResult TaskStore::import_markdown(std::string_view markdown,
                                        bool overwrite, std::string* error) {
  ImportResult result;
  std::string parse_error;
  auto cards = parse_markdown_cards(markdown, &parse_error);
  if (!parse_error.empty()) {
    result.errors.push_back(parse_error);
    if (error) *error = parse_error;
    return result;
  }
  if (cards.empty()) {
    result.ok = true;
    return result;
  }

  auto existing = load_all(nullptr);

  std::set<std::string> imported;
  for (const auto& card : cards) {
    if (!imported.insert(card.id).second) {
      result.errors.push_back("duplicate card id: " + card.id);
    }
    if (!overwrite && existing.find(card.id) != existing.end()) {
      result.errors.push_back("task already exists: " + card.id);
    }
  }
  if (!result.errors.empty()) {
    if (error) *error = result.errors.front();
    return result;
  }

  std::map<std::string, Task> combined = existing;
  std::map<std::string, Task> incoming;
  const std::string now = now_iso8601();
  for (const auto& card : cards) {
    Task task;
    task.id = card.id;
    task.title = card.title;
    task.depends_on = card.depends_on;
    task.status = card.depends_on.empty() ? TaskStatus::Ready
                                          : TaskStatus::Blocked;
    task.created_at = now;
    task.updated_at = now;
    if (!card.body.empty()) {
      task.spec["summary"] = card.body;
    }
    incoming[task.id] = task;
    combined[task.id] = task;
  }
  std::vector<std::string> cycle;
  if (has_cycle_impl(combined, &cycle)) {
    std::string message = "dependency cycle detected";
    if (!cycle.empty()) {
      message += ": ";
      for (std::size_t i = 0; i < cycle.size(); ++i) {
        if (i != 0) message += " -> ";
        message += cycle[i];
      }
    }
    result.errors.push_back(message);
    if (error) *error = message;
    return result;
  }

  std::string write_error;
  for (auto& [id, task] : incoming) {
    if (!write_task(task, &write_error)) {
      result.errors.push_back(write_error);
      if (error) *error = write_error;
      return result;
    }
    append_event(overwrite && existing.count(id) ? "updated" : "created", id, "",
                 std::string(to_string(task.status)), "import", "markdown",
                 task_to_json(task), nullptr);
    result.imported_ids.push_back(id);
  }
  write_index(nullptr);
  result.ok = true;
  return result;
}

}  // namespace kantoku::task
