#include "tui/local_host.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <utility>

#include "core/agent/agent_config.h"
#include "core/exec/process.h"
#include "core/exec/projection.h"
#include "core/session/session_store.h"
#include "core/task/task.h"
#include "platform/platform.h"
#include "tui/commands.h"
#include "tui/overlay.h"

namespace kantoku::tui {
namespace {

using kantoku::session::EntryType;
using kantoku::session::Session;
using kantoku::session::SessionEntry;

std::string content_text(const nlohmann::json& content) {
  if (content.is_string()) {
    return content.get<std::string>();
  }
  if (content.is_array()) {
    std::string out;
    for (const auto& block : content) {
      out += content_text(block);
    }
    return out;
  }
  if (content.is_object()) {
    const std::string type = content.value("type", std::string());
    if (type == "tool_use") {
      return "[tool: " + content.value("name", std::string("?")) + "]";
    }
    if (type == "tool_result") {
      return content_text(content.value("content", nlohmann::json()));
    }
    if (type == "image") {
      return "[image]";
    }
    if (content.contains("text") && content["text"].is_string()) {
      return content["text"].get<std::string>();
    }
    if (content.contains("content")) {
      return content_text(content["content"]);
    }
    return content.dump();
  }
  if (content.is_null()) {
    return {};
  }
  return content.dump();
}

bool content_is_tool_result(const nlohmann::json& content) {
  if (!content.is_array()) {
    return false;
  }
  for (const auto& block : content) {
    if (block.is_object() && block.value("type", std::string()) ==
                                  "tool_result") {
      return true;
    }
  }
  return false;
}

std::string value_string(const nlohmann::json& value, const char* key) {
  if (!value.is_object() || !value.contains(key)) {
    return {};
  }
  const auto& field = value[key];
  return field.is_string() ? field.get<std::string>() : field.dump();
}

bool task_terminal(kantoku::task::TaskStatus status) {
  return kantoku::task::is_terminal(status);
}

std::pair<std::string, std::string> split_ids(const std::string& argument) {
  const std::size_t space = argument.find(' ');
  if (space == std::string::npos) {
    return {argument, {}};
  }
  return {argument.substr(0, space),
          trim_copy(argument.substr(space + 1))};
}

}  // namespace

LocalTuiHost::LocalTuiHost(LocalHostOptions options)
    : options_(std::move(options)) {}

bool LocalTuiHost::initialize(std::string* error) {
  workspace_ = options_.workspace.empty() ? std::filesystem::current_path()
                                         : options_.workspace;
  data_dir_ = options_.data_dir.empty()
                  ? kantoku::platform::resolve_data_dir(workspace_)
                  : options_.data_dir;
  if (data_dir_.empty() || !kantoku::platform::ensure_directory(data_dir_)) {
    if (error) {
      *error = "unable to create the data directory " +
               kantoku::platform::path_to_utf8(data_dir_);
    }
    return false;
  }

  load_state();
  load_models();
  if (!options_.model.empty()) {
    model_ = options_.model;
  }
  if (model_.empty()) {
    model_ = models_.empty() ? "default" : models_.front();
  }
  if (std::find(models_.begin(), models_.end(), model_) == models_.end()) {
    models_.insert(models_.begin(), model_);
  }

  scan_sessions();
  if (!options_.session_selector.empty()) {
    const std::string selector = options_.session_selector;
    for (const SessionRecord& record : sessions_) {
      if (record.view.id == selector ||
          record.view.id.find(selector) != std::string::npos ||
          record.view.title.find(selector) != std::string::npos) {
        current_session_id_ = record.view.id;
        break;
      }
    }
  }
  if (current_session_id_.empty() && !sessions_.empty()) {
    current_session_id_ = sessions_.front().view.id;
  }
  if (!current_session_id_.empty()) {
    load_current_session();
  }

  load_tasks();
  load_attention();
  load_mcp();

  if (options_.demo) {
    seed_demo();
  }
  dirty_ = true;
  return true;
}

void LocalTuiHost::load(TuiModel& model) {
  dirty_ = false;
  rebuild(model);
}

void LocalTuiHost::refresh(TuiModel& model) {
  if (dirty_) {
    dirty_ = false;
    rebuild(model);
  }
  if (!pending_status_.empty()) {
    model.status = pending_status_;
    pending_status_.clear();
  }
}

void LocalTuiHost::set_pending_status(std::string status) {
  pending_status_ = std::move(status);
}

void LocalTuiHost::append_runtime(TuiModel& model, TimelineView entry) {
  runtime_timeline_.push_back(entry);
  model.timeline.push_back(std::move(entry));
}

void LocalTuiHost::load_state() {
  pinned_workspaces_.clear();
  pinned_projects_.clear();
  pinned_sessions_.clear();
  model_.clear();

  const auto path = data_dir_ / "tui-state.json";
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return;
  }
  nlohmann::json state = nlohmann::json::parse(in, nullptr, false);
  if (state.is_discarded() || !state.is_object()) {
    return;
  }
  auto read_set = [&](const char* key, std::set<std::string>& out) {
    if (!state.contains("pins") || !state["pins"].is_object()) {
      return;
    }
    const auto& pins = state["pins"];
    if (!pins.contains(key) || !pins[key].is_array()) {
      return;
    }
    for (const auto& value : pins[key]) {
      if (value.is_string()) {
        out.insert(value.get<std::string>());
      }
    }
  };
  read_set("workspace", pinned_workspaces_);
  read_set("project", pinned_projects_);
  read_set("session", pinned_sessions_);
  if (state.contains("model") && state["model"].is_string()) {
    model_ = state["model"].get<std::string>();
  }
}

void LocalTuiHost::save_state() const {
  nlohmann::json state;
  state["pins"]["workspace"] = pinned_workspaces_;
  state["pins"]["project"] = pinned_projects_;
  state["pins"]["session"] = pinned_sessions_;
  state["model"] = model_;

  const auto path = data_dir_ / "tui-state.json";
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (out) {
    out << state.dump(2) << "\n";
  }
}

void LocalTuiHost::load_models() {
  models_.clear();
  auto add = [&](const std::string& name) {
    if (name.empty()) {
      return;
    }
    if (std::find(models_.begin(), models_.end(), name) == models_.end()) {
      models_.push_back(name);
    }
  };

  const auto loaded = kantoku::agent::load_agent_config(data_dir_);
  if (loaded.ok) {
    add(loaded.config.provider.model);
    add(loaded.config.roles.model_for(kantoku::agent::Role::Design));
    add(loaded.config.roles.model_for(kantoku::agent::Role::Supervisor));
    add(loaded.config.roles.model_for(kantoku::agent::Role::Compaction));
  }
  add(model_);
  add("default");
}

void LocalTuiHost::scan_sessions() {
  sessions_.clear();
  const auto directory = kantoku::session::sessions_directory(data_dir_);

  int loaded_count = 0;
  for (const auto& path : kantoku::session::list_session_files(directory)) {
    if (++loaded_count > 200) {
      break;
    }
    std::string error;
    auto session = Session::load(path, &error);
    if (!session.has_value()) {
      continue;
    }
    SessionRecord record;
    record.view.id = session->header().id;
    record.view.title = session->header().title;
    record.view.project = session->header().projectId;
    record.view.parent_id = session->header().parentSessionId;
    record.view.status = SessionStatus::Idle;
    record.path = path;
    // Sessions live in sessions.db; the update time comes from the store.
    std::uintmax_t stored_size = 0;
    std::int64_t stored_seconds = 0;
    std::string stamp_error;
    if (kantoku::session::store_stamp(path, &stored_size, &stored_seconds,
                                      &stamp_error)) {
      const auto offset = std::chrono::system_clock::from_time_t(stored_seconds) -
                          std::chrono::system_clock::now();
      record.modified =
          std::filesystem::file_time_type::clock::now() +
          std::chrono::duration_cast<std::filesystem::file_time_type::duration>(
              offset);
    } else {
      record.modified = {};
    }
    sessions_.push_back(std::move(record));
  }

  std::stable_sort(sessions_.begin(), sessions_.end(),
                   [](const SessionRecord& left, const SessionRecord& right) {
                     return left.modified > right.modified;
                   });
}

std::optional<kantoku::session::Session> LocalTuiHost::load_session(
    const std::string& id, std::string* error) {
  SessionRecord* record = find_record(id);
  if (record == nullptr || record->path.empty()) {
    if (error) {
      *error = "session not found: " + id;
    }
    return std::nullopt;
  }
  return Session::load(record->path, error);
}

LocalTuiHost::SessionRecord* LocalTuiHost::find_record(
    const std::string& id) {
  for (SessionRecord& record : sessions_) {
    if (record.view.id == id) {
      return &record;
    }
  }
  return nullptr;
}

void LocalTuiHost::load_current_session() {
  current_.reset();
  if (current_session_id_.empty()) {
    session_timeline_.clear();
    return;
  }
  std::string error;
  auto session = load_session(current_session_id_, &error);
  if (!session.has_value()) {
    session_timeline_.clear();
    return;
  }
  current_ = std::move(session);
  load_timeline_from_session();
}

void LocalTuiHost::load_timeline_from_session() {
  session_timeline_.clear();
  if (!current_) {
    return;
  }
  for (const SessionEntry& entry : current_->entries()) {
    TimelineView view;
    view.source_id = entry.id();
    const nlohmann::json& value = entry.value;
    switch (entry.type) {
      case EntryType::Message: {
        const std::string role = value_string(value, "role");
        const nlohmann::json& content =
            value.contains("content") ? value["content"] : nlohmann::json();
        const std::string text = content_text(content);
        if (text.empty()) {
          continue;
        }
        view.body = text;
        if (role == "user" && content_is_tool_result(content)) {
          view.kind = TimelineKind::Tool;
          view.title = "tool result";
          view.folded = true;
        } else if (role == "user") {
          view.kind = TimelineKind::User;
          view.title = "You";
        } else if (role == "assistant") {
          view.kind = TimelineKind::Assistant;
          view.title = "Kantoku";
        } else if (role == "tool") {
          view.kind = TimelineKind::Tool;
          view.title = "tool";
          view.folded = true;
        } else if (role == "system") {
          view.kind = TimelineKind::System;
          view.title = "system";
        } else {
          view.kind = TimelineKind::Notice;
          view.title = role;
        }
        if (value.contains("model") && value["model"].is_string()) {
          view.meta = value["model"].get<std::string>();
        }
        break;
      }
      case EntryType::Compaction: {
        view.kind = TimelineKind::Notice;
        view.title = "compaction";
        view.body = value_string(value, "summary");
        if (value.contains("tokensBefore") && value["tokensBefore"].is_number()) {
          view.meta = std::to_string(value["tokensBefore"].get<long long>()) +
                      " tokens before";
        }
        break;
      }
      case EntryType::BranchSummary:
        view.kind = TimelineKind::Notice;
        view.title = "branch summary";
        view.body = value_string(value, "summary");
        break;
      case EntryType::ModelChange:
        view.kind = TimelineKind::Notice;
        view.title = "model";
        view.body = value_string(value, "model");
        break;
      case EntryType::ContextEdit:
        view.kind = TimelineKind::Notice;
        view.title = "context edit";
        view.body = value_string(value, "targetId");
        break;
      case EntryType::TaskLink:
        view.kind = TimelineKind::Notice;
        view.title = "task link";
        view.body = value_string(value, "action") + " " +
                    value_string(value, "taskId");
        break;
      case EntryType::ProjectMove:
        view.kind = TimelineKind::Notice;
        view.title = "project move";
        view.body = value_string(value, "fromProject") + " -> " +
                    value_string(value, "toProject");
        break;
      case EntryType::ParentChange:
        view.kind = TimelineKind::Notice;
        view.title = "parent change";
        view.body = value_string(value, "fromParent") + " -> " +
                    value_string(value, "toParent");
        break;
      case EntryType::SessionInput:
        view.kind = TimelineKind::Notice;
        view.title = "session input";
        view.body = value_string(value, "content");
        break;
      case EntryType::SessionOutput:
        view.kind = TimelineKind::Notice;
        view.title = "session output";
        view.body = content_text(value.value("output", nlohmann::json()));
        break;
      case EntryType::Label:
        view.kind = TimelineKind::Notice;
        view.title = "label";
        view.body = value_string(value, "note");
        break;
      case EntryType::CommandSuggestion:
        view.kind = TimelineKind::Notice;
        view.title = "command suggestion";
        view.body = value_string(value, "command");
        break;
      case EntryType::CommandDecision:
        view.kind = TimelineKind::Notice;
        view.title = "command decision";
        view.body = value_string(value, "decision");
        break;
      case EntryType::Usage:
        continue;
      case EntryType::Session:
        continue;
      case EntryType::Unknown:
        view.kind = TimelineKind::Notice;
        view.title = "entry";
        view.body = value.dump();
        break;
    }
    session_timeline_.push_back(std::move(view));
  }

  constexpr std::size_t kLimit = 500;
  if (session_timeline_.size() > kLimit) {
    session_timeline_.erase(session_timeline_.begin(),
                            session_timeline_.end() -
                                static_cast<std::ptrdiff_t>(kLimit));
  }
}

void LocalTuiHost::load_tasks() {
  tasks_.clear();
  kantoku::task::TaskStore store(data_dir_);
  std::string error;
  if (!store.initialize(&error)) {
    return;
  }
  const std::vector<kantoku::task::Task> tasks = store.list_tasks(&error);
  std::map<std::string, int> children;
  for (const auto& task : tasks) {
    if (task.parent_id.has_value()) {
      ++children[*task.parent_id];
    }
  }
  for (const auto& task : tasks) {
    TaskView view;
    view.id = task.id;
    view.title = task.title;
    view.status = std::string(kantoku::task::to_string(task.status));
    view.total = 1 + children[task.id];
    view.done = task_terminal(task.status) ? 1 : 0;
    for (const auto& other : tasks) {
      if (other.parent_id.has_value() && *other.parent_id == task.id &&
          task_terminal(other.status)) {
        ++view.done;
      }
    }
    if (task.priority != 0) {
      view.detail = "priority " + std::to_string(task.priority);
    }
    tasks_.push_back(std::move(view));
  }
}

void LocalTuiHost::load_attention() {
  attention_.clear();
  kantoku::task::TaskStore store(data_dir_);
  std::string error;
  if (!store.initialize(&error)) {
    return;
  }
  for (const auto& escalation : store.list_escalations(&error)) {
    if (escalation.answered || escalation.status == "answered") {
      continue;
    }
    AttentionView view;
    view.kind = AttentionView::Kind::Escalation;
    view.id = escalation.id;
    view.task_id = escalation.task_id;
    view.summary = escalation.question;
    view.detail = escalation.guidance;
    view.status = escalation.status;
    attention_.push_back(std::move(view));
  }
  for (const auto& card : store.list_triage(&error)) {
    AttentionView view;
    view.kind = AttentionView::Kind::Triage;
    view.id = card.id;
    view.task_id = card.task_id;
    view.summary = card.failure_class;
    view.detail = card.detail;
    view.status = "open";
    attention_.push_back(std::move(view));
  }
}

void LocalTuiHost::load_mcp() {
  mcp_.clear();
  const auto path = data_dir_ / "mcp.json";
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return;
  }
  nlohmann::json document = nlohmann::json::parse(in, nullptr, false);
  if (document.is_discarded() || !document.is_object() ||
      !document.contains("servers") || !document["servers"].is_array()) {
    return;
  }
  for (const auto& server : document["servers"]) {
    if (!server.is_object()) {
      continue;
    }
    McpServerView view;
    view.name = value_string(server, "name");
    if (view.name.empty()) {
      continue;
    }
    view.status = server.value("status", std::string("configured"));
    view.tools = server.value("tools", 0);
    view.enabled = server.value("enabled", true);
    mcp_.push_back(std::move(view));
  }
}

void LocalTuiHost::ensure_workspace_entries() {
  workspaces_.clear();
  const std::string current = kantoku::platform::path_to_utf8(workspace_);
  std::set<std::string> seen;
  for (const std::string& path : pinned_workspaces_) {
    WorkspaceView view;
    view.path = path;
    view.pinned = true;
    view.current = path == current;
    seen.insert(path);
    workspaces_.push_back(std::move(view));
  }
  if (!seen.contains(current)) {
    WorkspaceView view;
    view.path = current;
    view.current = true;
    workspaces_.push_back(std::move(view));
  }
}

void LocalTuiHost::ensure_project_entries() {
  projects_.clear();
  std::map<std::string, int> counts;
  for (const SessionRecord& record : sessions_) {
    if (!record.view.project.empty()) {
      ++counts[record.view.project];
    }
  }
  std::set<std::string> ids;
  for (const std::string& id : pinned_projects_) {
    ids.insert(id);
  }
  for (const auto& pair : counts) {
    ids.insert(pair.first);
  }
  if (!current_project_.empty()) {
    ids.insert(current_project_);
  }
  for (const std::string& id : ids) {
    ProjectView view;
    view.id = id;
    view.name = id;
    view.pinned = pinned_projects_.contains(id);
    view.sessions = counts[id];
    projects_.push_back(std::move(view));
  }
}

void LocalTuiHost::apply_pins_and_depths() {
  for (SessionRecord& record : sessions_) {
    record.view.pinned = pinned_sessions_.contains(record.view.id);
    record.view.current = record.view.id == current_session_id_;
    record.view.depth = 0;
    std::string parent = record.view.parent_id;
    int guard = 0;
    while (!parent.empty() && guard++ < 64) {
      ++record.view.depth;
      const SessionRecord* found = nullptr;
      for (const SessionRecord& candidate : sessions_) {
        if (candidate.view.id == parent) {
          found = &candidate;
          break;
        }
      }
      if (found == nullptr) {
        break;
      }
      parent = found->view.parent_id;
    }
  }
  std::stable_sort(sessions_.begin(), sessions_.end(),
                   [](const SessionRecord& left, const SessionRecord& right) {
                     if (left.view.pinned != right.view.pinned) {
                       return left.view.pinned;
                     }
                     return left.modified > right.modified;
                   });
}

void LocalTuiHost::rebuild(TuiModel& model) {
  ensure_workspace_entries();
  ensure_project_entries();
  apply_pins_and_depths();

  model.header.workspace = kantoku::platform::path_to_utf8(workspace_);
  model.header.project = current_project_;
  model.header.model = model_;
  model.header.mode = "Supervise";
  model.header.supervisor_tokens = 0;
  model.header.worker_tokens = 0;
  model.header.cache_rate = 0.0;
  model.header.context_used = 0;
  model.header.context_limit = 200000;
  if (current_.has_value()) {
    const auto usage = current_->aggregate_usage();
    model.header.supervisor_tokens = static_cast<long>(
        usage.inputTokens + usage.outputTokens);
    model.header.context_used = static_cast<long>(
        usage.inputTokens + usage.outputTokens + usage.cacheReadTokens +
        usage.cacheWriteTokens);
    const long denominator = static_cast<long>(
        usage.inputTokens + usage.cacheReadTokens);
    if (denominator > 0) {
      model.header.cache_rate =
          static_cast<double>(usage.cacheReadTokens) / denominator;
    }
  }

  workers_.clear();
  for (const TaskView& task : tasks_) {
    if (task.status == "running" || task.status == "queued" ||
        task.status == "verifying") {
      WorkerView worker;
      worker.name = task.id;
      worker.status = task.status;
      workers_.push_back(std::move(worker));
    }
  }

  model.workspaces = workspaces_;
  model.projects = projects_;
  model.sessions.clear();
  for (const SessionRecord& record : sessions_) {
    model.sessions.push_back(record.view);
  }
  if (reload_timeline_) {
    model.timeline = session_timeline_;
    for (const TimelineView& entry : runtime_timeline_) {
      model.timeline.push_back(entry);
    }
    reload_timeline_ = false;
  }
  model.tasks = tasks_;
  model.attention = attention_;
  model.mcp_servers = mcp_;
  model.workers = workers_;
  model.models = models_;

  if (!pending_status_.empty()) {
    model.status = pending_status_;
    pending_status_.clear();
  }
  dirty_ = false;
}

void LocalTuiHost::on_prompt(TuiModel& model, std::string_view text,
                             bool steer) {
  if (!text.empty() && text.front() == '!') {
    const std::string command(text.substr(1));
    auto runner = kantoku::exec::make_process_runner();
    if (runner == nullptr) {
      TimelineView notice;
      notice.kind = TimelineKind::Notice;
      notice.body = "process runner is not available";
      append_runtime(model, std::move(notice));
      set_pending_status("!unable to run the command");
      return;
    }
    auto request =
        kantoku::exec::make_shell_request(command, workspace_, {}, 120000);
    const kantoku::exec::ProcessResult result = runner->run(request);
    kantoku::exec::ProjectionOptions projection;
    projection.max_bytes = 4000;
    const kantoku::exec::ProjectedOutput projected =
        kantoku::exec::project_output(result.std_out + result.std_err,
                                      projection);
    TimelineView entry;
    entry.kind = TimelineKind::Tool;
    entry.title = "shell: " + command;
    entry.body = projected.text;
    entry.folded = true;
    entry.meta = "exit " + std::to_string(result.exit_code);
    append_runtime(model, std::move(entry));
    set_pending_status(result.ok()
                           ? "command finished"
                           : "!command exited with " +
                                 std::to_string(result.exit_code));
    return;
  }

  TimelineView notice;
  notice.kind = TimelineKind::Notice;
  notice.title = steer ? "steering" : "follow-up";
  notice.body = steer
                    ? "Steering input recorded. No supervisor is attached to "
                      "this TUI session yet."
                    : "Follow-up recorded. No supervisor is attached to this "
                      "TUI session yet.";
  append_runtime(model, std::move(notice));
  set_pending_status(steer ? "steering input recorded"
                           : "follow-up recorded");
}

void LocalTuiHost::on_command(TuiModel& model, const UiCommand& command) {
  const std::string& name = command.name;
  const std::string& argument = command.argument;

  if (name == "session.focus" || name == "session.resume") {
    if (find_record(argument) != nullptr) {
      current_session_id_ = argument;
      runtime_timeline_.clear();
      load_current_session();
      reload_timeline_ = true;
      dirty_ = true;
      set_pending_status("session: " + argument);
    } else {
      set_pending_status("!session not found: " + argument);
    }
    return;
  }

  if (name == "workspace.open") {
    workspace_ = kantoku::platform::path_from_utf8(argument);
    data_dir_ = kantoku::platform::resolve_data_dir(workspace_);
    kantoku::platform::ensure_directory(data_dir_);
    pinned_workspaces_.clear();
    pinned_projects_.clear();
    pinned_sessions_.clear();
    load_state();
    sessions_.clear();
    current_.reset();
    session_timeline_.clear();
    runtime_timeline_.clear();
    current_session_id_.clear();
    current_project_.clear();
    scan_sessions();
    if (!sessions_.empty()) {
      current_session_id_ = sessions_.front().view.id;
      load_current_session();
    }
    load_models();
    if (std::find(models_.begin(), models_.end(), model_) == models_.end()) {
      models_.insert(models_.begin(), model_);
    }
    load_tasks();
    load_attention();
    load_mcp();
    dirty_ = true;
    reload_timeline_ = true;
    set_pending_status("workspace: " + argument);
    return;
  }

  if (name == "project.open") {
    current_project_ = argument;
    dirty_ = true;
    set_pending_status("project: " + argument);
    return;
  }
  if (name == "project.new") {
    set_pending_status("!use /project <name> to create a project section");
    return;
  }

  if (name == "pin.toggle") {
    const std::size_t colon = argument.find(':');
    const std::string scope = argument.substr(0, colon);
    const std::string id =
        colon == std::string::npos ? argument : argument.substr(colon + 1);
    auto toggle = [&](std::set<std::string>& set) {
      if (set.contains(id)) {
        set.erase(id);
      } else {
        set.insert(id);
      }
    };
    if (scope == "workspace") {
      toggle(pinned_workspaces_);
    } else if (scope == "project") {
      toggle(pinned_projects_);
    } else {
      toggle(pinned_sessions_);
    }
    save_state();
    dirty_ = true;
    set_pending_status((pinned_sessions_.contains(id) ||
                        pinned_projects_.contains(id) ||
                        pinned_workspaces_.contains(id))
                           ? "pinned: " + argument
                           : "unpinned: " + argument);
    return;
  }

  if (name == "session.move") {
    const auto [source, target] = split_ids(argument);
    if (source.empty() || target.empty()) {
      set_pending_status("!move needs a source and a target session");
      return;
    }
    std::string error;
    auto session = load_session(source, &error);
    if (!session.has_value()) {
      set_pending_status("!move failed: " + error);
      return;
    }
    const std::string previous = session->header().parentSessionId;
    const std::string parent = target == "__root__" ? std::string() : target;
    session->header().parentSessionId = parent;
    session->append_parent_change(previous, parent, "tui");
    if (!session->save(&error)) {
      set_pending_status("!move failed: " + error);
      return;
    }
    if (SessionRecord* record = find_record(source)) {
      record->view.parent_id = parent;
    }
    if (current_.has_value() && current_->header().id == source) {
      current_ = std::move(session);
      load_timeline_from_session();
      reload_timeline_ = true;
    }
    dirty_ = true;
    set_pending_status("moved " + source + " -> " +
                       (parent.empty() ? "workspace root" : parent));
    return;
  }

  if (name == "session.connect") {
    const auto [source, target] = split_ids(argument);
    std::string error;
    auto session = load_session(target, &error);
    if (!session.has_value()) {
      set_pending_status("!connect failed: " + error);
      return;
    }
    session->append_label(source, "connected from " + source);
    session->save(&error);
    set_pending_status("connected " + source + " -> " + target);
    return;
  }

  if (name == "task.open") {
    for (const TaskView& task : tasks_) {
      if (task.id != argument) {
        continue;
      }
      TimelineView notice;
      notice.kind = TimelineKind::Notice;
      notice.title = "task " + task.id;
      notice.body = task.title + "  [" + task.status + "]";
      append_runtime(model, std::move(notice));
      set_pending_status("task: " + task.id);
      return;
    }
    set_pending_status("!task not found: " + argument);
    return;
  }

  if (name == "triage.resolve") {
    kantoku::task::TaskStore store(data_dir_);
    std::string error;
    store.initialize(&error);
    bool resolved = false;
    for (const AttentionView& item : attention_) {
      if (item.id != argument) {
        continue;
      }
      if (item.kind == AttentionView::Kind::Escalation) {
        std::string answer = "acknowledged";
        const auto escalation = store.get_escalation(argument);
        if (escalation.has_value() && !escalation->expect.empty()) {
          answer = escalation->expect.front();
        }
        resolved = store.answer_escalation(argument, answer,
                                           "resolved from the TUI", &error);
      } else {
        resolved = true;
      }
      break;
    }
    attention_.erase(
        std::remove_if(attention_.begin(), attention_.end(),
                       [&](const AttentionView& item) {
                         return item.id == argument;
                       }),
        attention_.end());
    dirty_ = true;
    set_pending_status(resolved ? "resolved: " + argument
                                : "!could not resolve: " + argument);
    return;
  }

  if (name == "mcp.toggle") {
    for (McpServerView& server : mcp_) {
      if (server.name == argument) {
        server.enabled = !server.enabled;
        set_pending_status(std::string(server.enabled ? "enabled: "
                                                      : "disabled: ") +
                           argument);
        return;
      }
    }
    set_pending_status("!MCP server not found: " + argument);
    return;
  }

  if (name == "context.prune") {
    if (current_.has_value()) {
      current_->append_context_edit(argument, nlohmann::json(), true);
      std::string error;
      current_->save(&error);
    }
    TimelineView notice;
    notice.kind = TimelineKind::Notice;
    notice.body = "pruned tool output " + argument + " from the context";
    append_runtime(model, std::move(notice));
    set_pending_status("pruned: " + argument);
    return;
  }

  if (name == "context.compact") {
    TimelineView notice;
    notice.kind = TimelineKind::Notice;
    notice.body = "compaction requested; the supervisor will compact on its "
                  "next turn";
    append_runtime(model, std::move(notice));
    set_pending_status("compaction requested");
    return;
  }

  if (name == "session.branch") {
    if (!current_.has_value()) {
      set_pending_status("!no active session to branch");
      return;
    }
    if (!current_->set_active_leaf(argument)) {
      set_pending_status("!branch point not found: " + argument);
      return;
    }
    std::string error;
    current_->save(&error);
    runtime_timeline_.clear();
    load_timeline_from_session();
    reload_timeline_ = true;
    dirty_ = true;
    set_pending_status("branched at " + argument);
    return;
  }

  if (name == "model.select") {
    model_ = argument;
    save_state();
    dirty_ = true;
    set_pending_status("model: " + argument);
    return;
  }

  if (name == "triage.open") {
    set_pending_status("attention: " + argument);
    return;
  }

  set_pending_status("command: " + name +
                     (argument.empty() ? "" : " " + argument));
}

void LocalTuiHost::seed_demo() {
  if (!sessions_.empty() || !tasks_.empty() || !attention_.empty()) {
    return;
  }
  auto now = std::filesystem::file_time_type::clock::now();

  SessionRecord root;
  root.view.id = "demo-root";
  root.view.title = "Auth Refactor";
  root.view.project = "kantoku";
  root.view.status = SessionStatus::Working;
  root.view.current = true;
  root.modified = now;
  sessions_.push_back(root);

  SessionRecord child;
  child.view.id = "demo-child";
  child.view.title = "Bug Triage";
  child.view.project = "kantoku";
  child.view.parent_id = "demo-root";
  child.view.status = SessionStatus::NeedsAttention;
  child.view.unread = 2;
  child.modified = now - std::chrono::seconds(5);
  sessions_.push_back(child);

  current_session_id_ = "demo-root";
  session_timeline_ = {
      TimelineView{TimelineKind::User, "You", "Auth リファクタリングを進めて",
                   "demo", "", false, false},
      TimelineView{TimelineKind::Supervisor, "Supervisor",
                   "4 カードに分割して投入した。", "demo", "", false, false},
      TimelineView{TimelineKind::Tool, "dispatch (4 jobs)",
                   "queued T-12.1 .. T-12.4", "demo", "", true, false},
      TimelineView{TimelineKind::Assistant, "Kantoku",
                   "T-12.1 と T-12.2 は完了。T-12.3 がビルドで失敗している。",
                   "demo", "", false, false},
      TimelineView{TimelineKind::Escalation, "E-03 (T-12.3)",
                   "Build failed twice (LNK2019). pin-dep / revert / stop ?",
                   "demo", "", false, false},
  };
  tasks_ = {
      TaskView{"T-12", "Auth refactor", "running", 2, 4, ""},
      TaskView{"T-12.1", "Split session store", "done", 1, 1, ""},
      TaskView{"T-12.2", "Wire port routing", "done", 1, 1, ""},
      TaskView{"T-12.3", "Fix build", "failed", 0, 1, ""},
      TaskView{"T-12.4", "Write tests", "queued", 0, 1, ""},
  };
  attention_ = {
      AttentionView{AttentionView::Kind::Escalation, "E-03", "T-12.3",
                    "Build failed twice (LNK2019)", "Choose pin-dep, revert or stop.",
                    "open"},
      AttentionView{AttentionView::Kind::Triage, "TR-08", "T-12.3", "timeout",
                    "retry x2", "open"},
  };
  mcp_ = {
      McpServerView{"local", "connected", 6, true},
      McpServerView{"hancho", "connected", 12, true},
  };
  if (models_.empty()) {
    models_ = {"demo-model", "default"};
  }
  if (model_.empty()) {
    model_ = "demo-model";
  }
}

}  // namespace kantoku::tui
