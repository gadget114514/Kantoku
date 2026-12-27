#include "core/supervisor/session_manager.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>

#include "core/exec/process.h"
#include "core/git/worktree.h"
#include "core/project/ports.h"
#include "core/supervisor/types.h"
#include "platform/platform.h"

namespace kantoku::supervisor {
namespace {

std::string json_string(const nlohmann::json& value, const char* key) {
  if (!value.is_object() || !value.contains(key) || !value.at(key).is_string()) {
    return {};
  }
  return value.at(key).get<std::string>();
}

// Trims a user-supplied title and collapses its inner whitespace.
std::string clean_title(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  bool pending_space = false;
  for (char c : value) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) {
      out.push_back(' ');
      pending_space = false;
    }
    out.push_back(c);
  }
  return out;
}

std::vector<std::string> json_strings(const nlohmann::json& value,
                                      const char* key) {
  std::vector<std::string> result;
  if (!value.is_object() || !value.contains(key) || !value.at(key).is_array()) {
    return result;
  }
  for (const auto& item : value.at(key)) {
    if (item.is_string()) {
      result.push_back(item.get<std::string>());
    }
  }
  return result;
}

// Projects a published output to the fields the parent may see.
nlohmann::json project_output(const nlohmann::json& output) {
  nlohmann::json projected = nlohmann::json::object();
  for (const char* key : {"summary", "decisions", "artifacts", "openIssues"}) {
    if (output.contains(key)) {
      projected[key] = output.at(key);
    }
  }
  if (projected.empty()) {
    projected = output;
  }
  return projected;
}

std::string normalize_scope(std::string scope) {
  std::replace(scope.begin(), scope.end(), '\\', '/');
  while (scope.size() > 1 && scope.back() == '/') {
    scope.pop_back();
  }
  return scope;
}

// True when every child glob is covered by one of the parent globs.
bool scope_within(const std::vector<std::string>& child,
                  const std::vector<std::string>& parent) {
  if (child.empty() || parent.empty()) {
    return true;
  }
  for (const auto& raw : child) {
    const std::string item = normalize_scope(raw);
    bool covered = false;
    for (const auto& raw_parent : parent) {
      const std::string scope = normalize_scope(raw_parent);
      const std::size_t wildcard = scope.find_first_of("*?[");
      if (wildcard == std::string::npos) {
        if (item == scope ||
            (item.rfind(scope + "/", 0) == 0)) {
          covered = true;
          break;
        }
      } else {
        const std::string prefix = scope.substr(0, wildcard);
        if (item.rfind(prefix, 0) == 0) {
          covered = true;
          break;
        }
      }
    }
    if (!covered) {
      return false;
    }
  }
  return true;
}

std::map<std::string, nlohmann::json> ports_from_output(
    const nlohmann::json& output) {
  std::map<std::string, nlohmann::json> ports;
  if (!output.is_object()) {
    return ports;
  }
  if (output.contains("ports") && output.at("ports").is_object()) {
    for (const auto& [name, value] : output.at("ports").items()) {
      ports[name] = value;
    }
    return ports;
  }
  for (const char* key : {"summary", "decisions", "artifacts", "openIssues"}) {
    if (output.contains(key)) {
      ports[key] = output.at(key);
    }
  }
  // Anything else is treated as a custom output port.
  for (const auto& [name, value] : output.items()) {
    if (name == "summary" || name == "decisions" || name == "artifacts" ||
        name == "openIssues" || name == "ports" || name == "attachments") {
      continue;
    }
    ports[name] = value;
  }
  return ports;
}

std::vector<project::PortDefinition> parse_port_list(const nlohmann::json& value,
                                                     std::string* error) {
  std::vector<project::PortDefinition> ports;
  if (value.is_null()) {
    return ports;
  }
  if (!value.is_array()) {
    if (error != nullptr) {
      *error = "port list must be an array";
    }
    return ports;
  }
  for (const auto& item : value) {
    project::PortDefinition port = project::PortDefinition::from_json(item);
    if (port.name.empty()) {
      if (error != nullptr) {
        *error = "every port needs a name";
      }
      continue;
    }
    if (!project::parse_port_kind(port.kind).has_value()) {
      if (error != nullptr) {
        *error = "unknown port kind for '" + port.name + "': " + port.kind;
      }
      continue;
    }
    if (port.accept != "one" && port.accept != "many") {
      if (error != nullptr) {
        *error = "port '" + port.name + "' accept must be one or many";
      }
      continue;
    }
    ports.push_back(std::move(port));
  }
  return ports;
}

}  // namespace

SessionManageRequest SessionManageRequest::from_json(
    const nlohmann::json& arguments) {
  SessionManageRequest request;
  if (!arguments.is_object()) {
    return request;
  }
  request.action = json_string(arguments, "action");
  request.purpose = json_string(arguments, "purpose");
  request.task_ids = json_strings(arguments, "taskIds");
  request.session_id = json_string(arguments, "sessionId");
  request.source_session_id = json_string(arguments, "sourceSessionId");
  request.entry_id = json_string(arguments, "entryId");
  request.project_id = json_string(arguments, "projectId");
  request.parent_session_id = json_string(arguments, "parentSessionId");
  request.target_project_id = json_string(arguments, "targetProjectId");
  request.title = json_string(arguments, "title");
  request.goal = json_string(arguments, "goal");
  request.harness = json_string(arguments, "harness");
  request.status = json_string(arguments, "status");
  request.message = json_string(arguments, "message");
  request.cwd = json_string(arguments, "cwd");
  request.folders = json_strings(arguments, "folders");
  if (arguments.contains("useWorktree") ||
      arguments.contains("use_worktree")) {
    request.has_use_worktree = true;
    const auto& flag = arguments.contains("useWorktree")
                           ? arguments.at("useWorktree")
                           : arguments.at("use_worktree");
    request.use_worktree = flag.is_boolean() && flag.get<bool>();
  }
  request.attachments = json_strings(arguments, "attachments");
  request.from_port = json_string(arguments, "fromPort");
  request.to_port = json_string(arguments, "toPort");
  request.port_name = json_string(arguments, "portName");
  request.when = json_string(arguments, "when");
  request.scope = json_strings(arguments, "scope");
  request.rationale = json_string(arguments, "rationale");
  request.has_project_id = arguments.contains("projectId");
  request.has_source_session_id = arguments.contains("sourceSessionId");
  request.has_parent_session_id = arguments.contains("parentSessionId");
  if (arguments.contains("approved")) {
    request.approved = arguments.at("approved").get<bool>();
  }
  if (arguments.contains("output")) {
    request.output = arguments.at("output");
  }
  if (arguments.contains("ports")) {
    request.ports = arguments.at("ports");
  }
  if (arguments.contains("portValue")) {
    request.port_value = arguments.at("portValue");
  }
  if (arguments.contains("project")) {
    request.project = arguments.at("project");
  }
  if (arguments.contains("plan")) {
    request.plan = arguments.at("plan");
  } else if (arguments.contains("sessions")) {
    request.plan = arguments;
  }
  return request;
}

SessionManager::SessionManager(SessionManagerOptions options)
    : options_(std::move(options)),
      projects_(options_.data_dir),
      graph_(options_.data_dir, options_.workspace) {
  if (options_.process_runner != nullptr) {
    process_runner_ = options_.process_runner;
  } else {
    owned_process_runner_ = exec::make_process_runner();
    process_runner_ = owned_process_runner_.get();
  }
  projects_.initialize();
  graph_.load();
  restore_graph_sessions();
  load_audit_log();
}

void SessionManager::attach_root(session::Session root, std::string purpose) {
  SessionNodeInfo info;
  info.id = root.header().id;
  info.project_id = root.header().projectId;
  info.parent_id = root.header().parentSessionId;
  info.purpose = std::move(purpose);
  info.depth = 0;
  info.path = root.path().string();
  nodes_[info.id] = info;
  sessions_[info.id] = std::move(root);
  if (current_session_id_.empty()) {
    current_session_id_ = info.id;
  }

  project::SessionNode graph_node;
  graph_node.sessionId = info.id;
  graph_node.parentSessionId = info.parent_id;
  graph_node.projectId = info.project_id;
  graph_node.purpose = info.purpose;
  graph_node.addedBy = "user";
  graph_node.status = "active";
  graph_node.updatedAt = session::iso8601_now();
  graph_.upsert(graph_node);
  sync_node_from_graph(info.id);
  persist_graph();
}

const SessionNodeInfo* SessionManager::node(const std::string& id) const {
  const auto it = nodes_.find(id);
  return it == nodes_.end() ? nullptr : &it->second;
}

std::optional<session::Session> SessionManager::session(
    const std::string& id) const {
  const auto it = sessions_.find(id);
  if (it == sessions_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<session::SessionHeader> SessionManager::session_header(
    const std::string& id) const {
  const auto it = sessions_.find(id);
  if (it == sessions_.end()) {
    return std::nullopt;
  }
  return it->second.header();
}

bool SessionManager::reload_session_from_disk(const std::string& id,
                                              std::string* error) {
  auto it = sessions_.find(id);
  if (it == sessions_.end()) {
    if (error != nullptr) {
      *error = "session not found: " + id;
    }
    return false;
  }
  if (it->second.path().empty()) {
    return true;
  }
  std::string load_error;
  auto loaded = session::Session::load(it->second.path(), &load_error);
  if (!loaded.has_value()) {
    if (error != nullptr) {
      *error = load_error.empty() ? "failed to reload session" : load_error;
    }
    return false;
  }
  it->second = std::move(*loaded);
  return true;
}

std::vector<std::string> SessionManager::children_of(
    const std::string& id) const {
  return graph_.ordered_children(id);
}

bool SessionManager::is_descendant(const std::string& ancestor,
                                   const std::string& node_id) const {
  if (ancestor.empty() || node_id.empty() || ancestor == node_id) {
    return false;
  }
  if (graph_.is_descendant(ancestor, node_id)) {
    return true;
  }
  std::string cursor = node_id;
  std::set<std::string> seen;
  while (!cursor.empty() && seen.insert(cursor).second) {
    const auto it = nodes_.find(cursor);
    if (it == nodes_.end()) {
      return false;
    }
    if (it->second.parent_id == ancestor) {
      return true;
    }
    cursor = it->second.parent_id;
  }
  return false;
}

int SessionManager::depth(const std::string& id) const {
  const auto* found = node(id);
  return found == nullptr ? -1 : found->depth;
}

std::string SessionManager::parent_summary(const std::string& id) const {
  const auto found = sessions_.find(id);
  if (found == sessions_.end()) {
    return {};
  }
  const auto& entries = found->second.entries();
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (it->type == session::EntryType::SessionOutput &&
        it->value.contains("output") &&
        it->value.at("output").contains("summary") &&
        it->value.at("output").at("summary").is_string()) {
      return it->value.at("output").at("summary").get<std::string>();
    }
    if (it->type == session::EntryType::Compaction &&
        it->value.contains("summary") &&
        it->value.at("summary").is_string()) {
      return it->value.at("summary").get<std::string>();
    }
  }
  return {};
}

int SessionManager::compaction_events() const {
  int count = 0;
  for (const auto& [id, item] : sessions_) {
    (void)id;
    for (const auto& entry : item.entries()) {
      if (entry.type == session::EntryType::Compaction) {
        ++count;
      }
    }
  }
  return count;
}

void SessionManager::refresh_depths() {
  for (auto& [id, info] : nodes_) {
    (void)id;
    int depth = 0;
    std::string cursor = info.parent_id;
    std::set<std::string> seen;
    while (!cursor.empty() && seen.insert(cursor).second) {
      const auto it = nodes_.find(cursor);
      if (it == nodes_.end()) {
        break;
      }
      ++depth;
      cursor = it->second.parent_id;
    }
    info.depth = depth;
  }
}

int SessionManager::subtree_height(const std::string& id) const {
  int height = 0;
  const auto base = nodes_.find(id);
  if (base == nodes_.end()) {
    return height;
  }
  for (const auto& [node_id, info] : nodes_) {
    if (node_id == id || !is_descendant(id, node_id)) {
      continue;
    }
    height = std::max(height, info.depth - base->second.depth);
  }
  return height;
}

void SessionManager::record_audit(const std::string& action,
                                  const std::string& actor,
                                  const std::string& rationale,
                                  const std::string& session_id,
                                  nlohmann::json data) {
  nlohmann::json entry = {
      {"at", session::iso8601_now()},
      {"actor", actor},
      {"rationale", rationale},
      {"action", action},
      {"sessionId", session_id},
      {"data", std::move(data)},
  };
  // Persist each record as one JSON line so the trail survives a restart
  // (the in-memory vector alone was lost on exit).
  if (!options_.data_dir.empty()) {
    std::ofstream out(options_.data_dir / "audit.jsonl",
                      std::ios::app | std::ios::binary);
    if (out) {
      out << entry.dump() << '\n';
    }
  }
  audit_.push_back(std::move(entry));
}

void SessionManager::load_audit_log() {
  if (options_.data_dir.empty()) {
    return;
  }
  std::ifstream in(options_.data_dir / "audit.jsonl", std::ios::binary);
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) {
      continue;
    }
    const auto parsed = nlohmann::json::parse(line, nullptr, false);
    if (!parsed.is_discarded()) {
      audit_.push_back(parsed);
    }
  }
}

std::string SessionManager::build_initial_context(
    const SessionNodeInfo& child, const SessionNodeInfo* parent) const {
  std::ostringstream context;
  context << "[SESSION PURPOSE] " << child.purpose << "\n";
  if (parent != nullptr) {
    if (!parent->purpose.empty()) {
      context << "[PARENT PURPOSE] " << parent->purpose << "\n";
    }
    const std::string summary = parent_summary(parent->id);
    if (!summary.empty()) {
      context << "[PARENT SUMMARY] " << summary << "\n";
    }
    if (!parent->scope.empty()) {
      context << "[PARENT SCOPE] " << join(parent->scope, ", ") << "\n";
    }
  }
  if (!child.scope.empty()) {
    context << "[SESSION SCOPE] " << join(child.scope, ", ") << "\n";
  }
  if (!child.task_ids.empty()) {
    context << "[TASKS] " << join(child.task_ids, ", ") << "\n";
  }
  return context.str();
}

std::string SessionManager::effective_project(const std::string& id) const {
  const std::string resolved = graph_.project_of(id);
  if (!resolved.empty() || graph_.find(id) != nullptr) {
    return resolved;
  }
  const auto it = nodes_.find(id);
  return it == nodes_.end() ? std::string() : it->second.project_id;
}

void SessionManager::sync_node_from_graph(const std::string& id) {
  auto info_it = nodes_.find(id);
  const project::SessionNode* graph_node = graph_.find(id);
  if (info_it == nodes_.end() || graph_node == nullptr) {
    return;
  }
  SessionNodeInfo& info = info_it->second;
  info.status = graph_node->status;
  info.project_id = effective_project(id);
  info.output_version = graph_node->outputVersion;
  info.last_seen_output_version = graph_node->lastSeenOutputVersion;
  info.unread = graph_node->unread();
  info.attention = graph_node->attention;
  info.children = static_cast<int>(graph_.children(id).size());
  info.input_ports.clear();
  for (const auto& port : graph_node->inPorts) {
    info.input_ports.push_back(port.name);
  }
  info.output_ports.clear();
  for (const auto& port : graph_node->outPorts) {
    info.output_ports.push_back(port.name);
  }
}

void SessionManager::sync_all_from_graph() {
  for (const auto& [id, info] : nodes_) {
    (void)info;
    sync_node_from_graph(id);
  }
}

void SessionManager::restore_graph_sessions() {
  if (options_.data_dir.empty() || graph_.nodes().empty()) {
    return;
  }
  const std::filesystem::path directory =
      session::sessions_directory(options_.data_dir);
  for (const auto& path : session::list_session_files(directory)) {
    std::string error;
    auto loaded = session::Session::load(path, &error);
    if (!loaded.has_value()) {
      continue;
    }
    const std::string id = loaded->header().id;
    const project::SessionNode* graph_node = graph_.find(id);
    if (graph_node == nullptr || sessions_.count(id) > 0) {
      continue;
    }
    SessionNodeInfo info;
    info.id = id;
    info.parent_id = graph_node->parentSessionId;
    info.project_id = graph_.project_of(id);
    info.purpose = loaded->header().title;
    info.path = loaded->path().string();
    info.status = graph_node->status;
    nodes_[id] = std::move(info);
    sessions_[id] = std::move(*loaded);
  }
  refresh_depths();
  sync_all_from_graph();
}

void SessionManager::persist_graph() {
  std::string error;
  graph_.save(&error);
}

void SessionManager::apply_deliveries(
    const project::PublishOutcome& outcome, SessionManageResult* result) {
  int delivered = 0;
  for (const auto& delivery : outcome.deliveries) {
    auto it = sessions_.find(delivery.toSession);
    if (it == sessions_.end()) {
      continue;
    }
    // The receiver may have newer entries written by its own agent run.
    // Reload before appending; save() rewrites the whole file.
    std::string reload_error;
    if (!reload_session_from_disk(delivery.toSession, &reload_error)) {
      if (result != nullptr) {
        result->data["deliveryErrors"].push_back(
            {{"sessionId", delivery.toSession}, {"error", reload_error}});
      }
      continue;
    }
    nlohmann::json meta = {
        {"usedVersion", delivery.version},
        {"when", delivery.when},
        {"diff", delivery.diff},
    };
    std::string content = delivery.content;
    if (!delivery.attachments.empty()) {
      meta["attachments"] = delivery.attachments;
      content += "\n\n[Attached files]\n";
      for (const auto& attachment : delivery.attachments) {
        content += "- " + attachment + "\n";
      }
    }
    it->second.append_session_input(content, delivery.fromSession,
                                    "in." + delivery.toPort, delivery.version,
                                    meta);
    std::string error;
    it->second.save(&error);
    if (delivery.wake) {
      graph_.wake(delivery.toSession);
    }
    sync_node_from_graph(delivery.toSession);
    ++delivered;
  }
  if (result != nullptr) {
    result->data["delivered"] = delivered;
  }
}

SessionManageResult SessionManager::handle(const SessionManageRequest& request,
                                           const std::string& actor,
                                           const std::string& rationale) {
  const std::string effective_rationale =
      request.rationale.empty() ? rationale : request.rationale;
  if (request.action == "create") {
    return create(request, actor);
  }
  if (request.action == "fork") {
    return fork(request, actor);
  }
  if (request.action == "branch") {
    return branch(request, actor);
  }
  if (request.action == "switch") {
    return switch_to(request, actor);
  }
  if (request.action == "publish_output" ||
      request.action == "summarize_back") {
    return publish(request, actor);
  }
  if (request.action == "archive" || request.action == "delete") {
    return archive(request, actor);
  }
  if (request.action == "move") {
    return move(request, actor);
  }
  if (request.action == "rename") {
    return rename(request, actor);
  }
  if (request.action == "send") {
    return send(request, actor);
  }
  if (request.action == "connect" || request.action == "disconnect") {
    return connect(request, actor);
  }
  if (request.action == "plan") {
    return handle_plan(request, actor);
  }
  if (request.action == "ports" || request.action == "port_set") {
    return handle_ports(request, actor);
  }
  if (request.action.rfind("project_", 0) == 0) {
    return handle_project(request, actor);
  }
  if (request.action == "mark_idle" || request.action == "idle" ||
      request.action == "mark_dormant" || request.action == "dormant" ||
      request.action == "wake" || request.action == "seen" ||
      request.action == "complete_project" || request.action == "replan") {
    return handle_lifecycle(request, actor);
  }

  SessionManageResult result;
  result.ok = false;
  result.error_class = "unknown_action";
  result.error = "unknown session_manage action: " + request.action;
  result.next_actions = {
      "use create, fork, branch, switch, rename, publish_output, archive, "
      "move, send, connect, disconnect, plan, ports, project_* or lifecycle"};
  return result;
}

SessionManageResult SessionManager::create(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  if (request.purpose.empty()) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error = "create requires a one-line 'purpose'";
    result.next_actions = {"provide purpose"};
    return result;
  }

  std::string parent_id;
  if (request.has_parent_session_id) {
    parent_id = request.parent_session_id;
  } else if (request.has_project_id) {
    // Project placement wins: the session sits at the Project root.
    parent_id.clear();
  } else if (!request.session_id.empty()) {
    parent_id = request.session_id;
  } else {
    parent_id = current_session_id_;
  }
  const SessionNodeInfo* parent = node(parent_id);
  const int new_depth = parent == nullptr ? 0 : parent->depth + 1;
  if (new_depth > options_.max_parent_depth) {
    result.ok = false;
    result.error_class = "session_depth_exceeded";
    result.error = "session parent depth " + std::to_string(new_depth) +
                   " exceeds the limit of " +
                   std::to_string(options_.max_parent_depth);
    result.next_actions = {"escalate to the user",
                           "reuse an existing session instead of nesting deeper"};
    return result;
  }

  std::string project_id;
  if (request.has_project_id && !request.project_id.empty()) {
    project_id = request.project_id;
  } else if (parent != nullptr) {
    project_id = effective_project(parent->id);
  } else if (request.has_project_id) {
    project_id = request.project_id;
  }

  if (parent != nullptr && !request.scope.empty() &&
      !scope_within(request.scope, parent->scope) && !request.approved) {
    result.ok = false;
    result.needs_confirmation = true;
    result.error_class = "scope_outside_parent";
    result.error = "the new session scope is outside the parent's scope";
    result.next_actions = {"confirm with the user", "retry with approved=true",
                           "narrow the child scope"};
    return result;
  }

  // Validate port definitions before creating any session file or worktree so
  // an invalid request cannot leave an orphan worktree/branch behind.
  std::vector<project::PortDefinition> in_ports;
  std::vector<project::PortDefinition> out_ports;
  std::string port_error;
  if (request.ports.is_object()) {
    if (request.ports.contains("in")) {
      in_ports = parse_port_list(request.ports.at("in"), &port_error);
    }
    if (request.ports.contains("out")) {
      out_ports = parse_port_list(request.ports.at("out"), &port_error);
    }
  }
  if (!port_error.empty()) {
    result.ok = false;
    result.error_class = "invalid_ports";
    result.error = port_error;
    result.next_actions = {"fix the port definitions"};
    return result;
  }

  std::string requested_cwd = request.cwd;
  if (requested_cwd.empty() && !request.folders.empty()) {
    requested_cwd = request.folders.front();
  }
  std::filesystem::path source_path = options_.workspace;
  if (!requested_cwd.empty()) {
    source_path = platform::path_from_utf8(requested_cwd);
    if (source_path.is_relative()) {
      source_path = options_.workspace / source_path;
    }
    source_path = source_path.lexically_normal();
  }
  const std::string header_project = parent == nullptr ? project_id : "";
  session::Session created =
      session::Session::create_in(options_.data_dir, request.purpose,
                                  platform::path_to_utf8(source_path),
                                  header_project);
  if (!request.harness.empty()) {
    created.header().harness = request.harness;
  }
  if (parent != nullptr) {
    created.header().parentSessionId = parent->id;
  }

  std::string worktree_skip_reason;
  if (request.use_worktree && process_runner_ != nullptr) {
    std::string worktree_error;
    auto worktree = git::create_worktree(
        created.header().id, source_path, *process_runner_, &worktree_error);
    if (worktree.has_value()) {
      created.header().cwd = worktree->worktree_path;
      created.header().worktree = std::move(worktree);
    } else if (worktree_error.rfind("not a git repository", 0) == 0) {
      // Non-git folders fall back to a normal session (design note: only
      // repositories need isolation).
      worktree_skip_reason = worktree_error;
    } else {
      std::error_code remove_error;
      std::filesystem::remove(created.path(), remove_error);
      result.ok = false;
      result.error_class = "worktree_create_failed";
      result.error = worktree_error.empty()
                         ? "failed to create git worktree"
                         : worktree_error;
      result.next_actions = {
          "verify git is installed and the repository has an initial commit",
          "retry with useWorktree=false to use the folder directly"};
      return result;
    }
  }

  SessionNodeInfo info;
  info.id = created.header().id;
  info.parent_id = parent == nullptr ? std::string() : parent->id;
  info.project_id = project_id;
  info.purpose = request.purpose;
  info.task_ids = request.task_ids;
  info.scope = request.scope;
  info.depth = new_depth;
  info.path = created.path().string();

  const std::string context = build_initial_context(info, parent);
  if (!request.message.empty()) {
    created.append_message("user", "[INSTRUCTION] " + request.message);
  }
  if (parent != nullptr) {
    const std::string summary = parent_summary(parent->id);
    if (!summary.empty()) {
      created.append_session_input(summary, parent->id, "parent_summary");
    }
  }
  for (const auto& task_id : request.task_ids) {
    created.append_task_link("attach", task_id);
  }
  created.append_message("user", context);

  std::string error;
  if (!created.save(&error)) {
    if (created.header().worktree.has_value() && process_runner_ != nullptr) {
      bool ignored_branch_deleted = false;
      bool ignored_auto_committed = false;
      git::detach_worktree(*created.header().worktree, *process_runner_,
                           "discard", "", &ignored_branch_deleted,
                           &ignored_auto_committed, nullptr);
    }
    std::error_code remove_error;
    std::filesystem::remove(created.path(), remove_error);
    result.ok = false;
    result.error_class = "session_write_failed";
    result.error = error;
    return result;
  }

  nodes_[info.id] = info;
  sessions_[info.id] = std::move(created);

  project::SessionNode graph_node;
  graph_node.sessionId = info.id;
  graph_node.parentSessionId = info.parent_id;
  graph_node.projectId = info.parent_id.empty() ? project_id : "";
  graph_node.purpose = info.purpose;
  graph_node.scope = info.scope;
  graph_node.addedBy =
      actor == "user" ? "user" : (info.parent_id.empty() ? "dynamic" : "spawn");
  graph_node.inPorts = std::move(in_ports);
  graph_node.outPorts = std::move(out_ports);
  graph_node.updatedAt = session::iso8601_now();
  graph_.upsert(graph_node);
  sync_node_from_graph(info.id);
  persist_graph();

  result.session_id = info.id;
  result.data = {
      {"sessionId", info.id},
      {"parentSessionId", info.parent_id},
      {"projectId", project_id},
      {"depth", info.depth},
      {"purpose", info.purpose},
      {"taskIds", info.task_ids},
      {"initialContext", context},
      {"cwd", created.header().cwd},
  };
  if (sessions_.at(info.id).header().worktree.has_value()) {
    result.data["worktree"] =
        sessions_.at(info.id).header().worktree->to_json();
  } else {
    result.data["worktree"] = nullptr;
  }
  if (!worktree_skip_reason.empty()) {
    result.data["worktreeSkipped"] = worktree_skip_reason;
  }
  record_audit("create", actor, request.purpose, info.id, result.data);
  return result;
}

bool SessionManager::set_harness(const std::string& id,
                                 const std::string& harness,
                                 std::string* error) {
  const auto it = sessions_.find(id);
  if (it == sessions_.end()) {
    if (error != nullptr) {
      *error = "session not found: " + id;
    }
    return false;
  }
  it->second.header().harness = harness;
  return it->second.save(error);
}

bool SessionManager::update_session_header(const std::string& id,
                                           const session::SessionHeader& header,
                                           std::string* error) {
  const auto it = sessions_.find(id);
  if (it == sessions_.end()) {
    return true;
  }
  it->second.header() = header;
  return it->second.save(error);
}

SessionManageResult SessionManager::fork(
    const SessionManageRequest& request, const std::string& actor) {  SessionManageResult result;
  const std::string source_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  const auto* source = node(source_id);
  if (source == nullptr) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "source session not found: " + source_id;
    return result;
  }
  std::string reload_error;
  if (!reload_session_from_disk(source_id, &reload_error)) {
    result.ok = false;
    result.error_class = "session_load_failed";
    result.error = reload_error.empty() ? "failed to reload source session"
                                        : reload_error;
    return result;
  }
  const int new_depth = source->depth + 1;
  if (new_depth > options_.max_parent_depth) {
    result.ok = false;
    result.error_class = "session_depth_exceeded";
    result.error = "fork depth " + std::to_string(new_depth) +
                   " exceeds the limit of " +
                   std::to_string(options_.max_parent_depth);
    result.next_actions = {"escalate to the user"};
    return result;
  }

  const session::Session& source_session = sessions_.at(source_id);
  const std::string target_leaf = request.entry_id.empty()
                                      ? source_session.active_leaf()
                                      : request.entry_id;
  if (!target_leaf.empty() && source_session.find(target_leaf) == nullptr) {
    result.ok = false;
    result.error_class = "entry_not_found";
    result.error = "fork entry not found: " + target_leaf;
    result.next_actions = {"pass a valid entryId"};
    return result;
  }
  session::Session forked = source_session.fork_branch(target_leaf);
  const std::string new_id = forked.header().id;
  forked.set_path(session::make_session_path(options_.data_dir, new_id));
  if (!request.harness.empty()) {
    forked.header().harness = request.harness;
  }
  if (forked.header().cwd.empty() && !options_.workspace.empty()) {
    forked.header().cwd = platform::path_to_utf8(options_.workspace);
  }

  std::string worktree_skip_reason;
  if (request.use_worktree && process_runner_ != nullptr) {
    std::filesystem::path source_path =
        platform::path_from_utf8(forked.header().cwd);
    if (source_path.is_relative()) {
      source_path = options_.workspace / source_path;
    }
    source_path = source_path.lexically_normal();
    std::string worktree_error;
    auto worktree = git::create_worktree(new_id, source_path,
                                         *process_runner_, &worktree_error);
    if (worktree.has_value()) {
      forked.header().cwd = worktree->worktree_path;
      forked.header().worktree = std::move(worktree);
    } else if (worktree_error.rfind("not a git repository", 0) == 0) {
      worktree_skip_reason = worktree_error;
    } else {
      result.ok = false;
      result.error_class = "worktree_create_failed";
      result.error = worktree_error.empty()
                         ? "failed to create git worktree"
                         : worktree_error;
      result.next_actions = {
          "verify git is installed and the repository has an initial commit",
          "retry with useWorktree=false to use the folder directly"};
      return result;
    }
  }

  SessionNodeInfo info;
  info.id = new_id;
  info.parent_id = source_id;
  info.project_id = effective_project(source_id);
  info.purpose = request.purpose.empty()
                     ? ("fork of " + source->purpose)
                     : request.purpose;
  info.task_ids = request.task_ids;
  info.depth = new_depth;
  info.path = forked.path().string();
  forked.header().title = info.purpose;

  for (const auto& task_id : request.task_ids) {
    forked.append_task_link("attach", task_id);
  }
  forked.append_message(
      "user", "[SESSION PURPOSE] " + info.purpose +
                  "\n[FORKED FROM] " + source_id);

  std::string error;
  if (!forked.save(&error)) {
    if (forked.header().worktree.has_value() && process_runner_ != nullptr) {
      bool ignored_branch_deleted = false;
      bool ignored_auto_committed = false;
      git::detach_worktree(*forked.header().worktree, *process_runner_,
                           "discard", "", &ignored_branch_deleted,
                           &ignored_auto_committed, nullptr);
    }
    std::error_code remove_error;
    std::filesystem::remove(forked.path(), remove_error);
    result.ok = false;
    result.error_class = "session_write_failed";
    result.error = error;
    return result;
  }
  nodes_[info.id] = info;
  sessions_[info.id] = std::move(forked);

  project::SessionNode graph_node;
  graph_node.sessionId = info.id;
  graph_node.parentSessionId = info.parent_id;
  graph_node.purpose = info.purpose;
  graph_node.addedBy = "user";
  graph_node.updatedAt = session::iso8601_now();
  graph_.upsert(graph_node);
  sync_node_from_graph(info.id);
  persist_graph();

  result.session_id = info.id;
  result.data = {{"sessionId", info.id},
                 {"parentSessionId", source_id},
                 {"depth", info.depth},
                 {"purpose", info.purpose},
                 {"entryId", target_leaf},
                 {"cwd", sessions_.at(info.id).header().cwd}};
  if (sessions_.at(info.id).header().worktree.has_value()) {
    result.data["worktree"] =
        sessions_.at(info.id).header().worktree->to_json();
  } else {
    result.data["worktree"] = nullptr;
  }
  if (!worktree_skip_reason.empty()) {
    result.data["worktreeSkipped"] = worktree_skip_reason;
  }
  record_audit("fork", actor, info.purpose, info.id, result.data);
  return result;
}

SessionManageResult SessionManager::branch(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string target_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  auto it = sessions_.find(target_id);
  if (it == sessions_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + target_id;
    return result;
  }
  std::string reload_error;
  if (!reload_session_from_disk(target_id, &reload_error)) {
    result.ok = false;
    result.error_class = "session_load_failed";
    result.error = reload_error.empty() ? "failed to reload session"
                                        : reload_error;
    return result;
  }
  it = sessions_.find(target_id);
  if (request.entry_id.empty() || it->second.find(request.entry_id) == nullptr) {
    result.ok = false;
    result.error_class = "entry_not_found";
    result.error = "branch entry not found: " + request.entry_id;
    result.next_actions = {"pass a valid entryId"};
    return result;
  }
  it->second.set_active_leaf(request.entry_id);
  std::string error;
  if (!it->second.save(&error)) {
    result.ok = false;
    result.error_class = "session_write_failed";
    result.error = error;
    return result;
  }
  result.session_id = target_id;
  result.data = {{"activeLeaf", it->second.active_leaf()},
                 {"leafCount", it->second.leaves().size()},
                 {"branchEntries",
                  it->second.path_to(it->second.active_leaf()).size()}};
  record_audit("branch", actor, request.entry_id, target_id, result.data);
  return result;
}

SessionManageResult SessionManager::switch_to(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  if (nodes_.find(request.session_id) == nodes_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + request.session_id;
    return result;
  }
  current_session_id_ = request.session_id;
  graph_.wake(request.session_id);
  sync_node_from_graph(request.session_id);
  persist_graph();
  result.session_id = current_session_id_;
  result.data = {{"currentSessionId", current_session_id_}};
  record_audit("switch", actor, request.rationale, current_session_id_);
  return result;
}

SessionManageResult SessionManager::rename(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string target_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  const std::string title =
      clean_title(request.title.empty() ? request.purpose : request.title);
  if (title.empty()) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error = "rename requires a non-empty 'title'";
    result.next_actions = {"provide the new session title"};
    return result;
  }
  auto session_it = sessions_.find(target_id);
  if (session_it == sessions_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + target_id;
    return result;
  }
  session_it->second.header().title = title;
  std::string save_error;
  if (!session_it->second.save(&save_error)) {
    result.ok = false;
    result.error_class = "session_write_failed";
    result.error =
        save_error.empty() ? "failed to write the session" : save_error;
    return result;
  }
  // The graph carries the display title used by session.list; keep both
  // copies in step so the rename shows up without reloading the session file.
  if (project::SessionNode* graph_node = graph_.find(target_id);
      graph_node != nullptr) {
    graph_node->purpose = title;
    graph_node->updatedAt = session::iso8601_now();
  }
  if (auto node_it = nodes_.find(target_id); node_it != nodes_.end()) {
    node_it->second.purpose = title;
  }
  persist_graph();
  result.session_id = target_id;
  result.data = {{"sessionId", target_id}, {"title", title}};
  record_audit("rename", actor, request.rationale, target_id, result.data);
  return result;
}

SessionManageResult SessionManager::publish(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string target_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  auto it = sessions_.find(target_id);
  if (it == sessions_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + target_id;
    return result;
  }
  if (!request.output.is_object()) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error = "publish_output requires an 'output' object";
    result.next_actions = {"include summary, decisions, artifacts and openIssues"};
    return result;
  }
  const std::map<std::string, nlohmann::json> ports =
      ports_from_output(request.output);
  if (ports.empty()) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error =
        "publish_output requires an 'output' object with a non-empty 'summary'";
    result.next_actions = {"include summary, decisions, artifacts and openIssues"};
    return result;
  }

  std::string reload_error;
  if (!reload_session_from_disk(target_id, &reload_error)) {
    result.ok = false;
    result.error_class = "session_reload_failed";
    result.error = reload_error;
    return result;
  }

  std::vector<std::string> attachments;
  if (request.output.contains("attachments")) {
    if (!request.output.at("attachments").is_array()) {
      result.ok = false;
      result.error_class = "invalid_arguments";
      result.error = "publish_output 'attachments' must be an array of paths";
      return result;
    }
    for (const auto& item : request.output.at("attachments")) {
      if (item.is_string()) {
        attachments.push_back(item.get<std::string>());
      }
    }
  }

  auto& target = it->second;
  const project::PublishOutcome outcome =
      graph_.publish(target_id, ports, attachments);
  apply_deliveries(outcome, &result);

  const int version = outcome.outputVersion;
  nlohmann::json stored = request.output;
  if (!stored.contains("summary") && outcome.portVersions.contains("summary")) {
    const auto* graph_node = graph_.find(target_id);
    if (graph_node != nullptr) {
      const auto summary = graph_node->outValues.find("summary");
      if (summary != graph_node->outValues.end()) {
        stored["summary"] = summary->second.value;
      }
    }
  }
  if (outcome.updated) {
    target.append_session_output(stored, version);
    std::string error;
    if (!target.save(&error)) {
      result.ok = false;
      result.error_class = "session_write_failed";
      result.error = error;
      return result;
    }
  }
  sync_node_from_graph(target_id);

  std::string delivered_to;
  for (const auto& delivery : outcome.deliveries) {
    const auto* info = node(target_id);
    if (info != nullptr && delivery.toSession == info->parent_id) {
      delivered_to = delivery.toSession;
      break;
    }
  }
  if (delivered_to.empty() && !outcome.deliveries.empty()) {
    delivered_to = outcome.deliveries.front().toSession;
  }

  result.session_id = target_id;
  result.data = {{"version", version},
                 {"deliveredTo", delivered_to},
                 {"portVersions", outcome.portVersions}};
  if (!outcome.ok) {
    result.ok = false;
    result.error_class = outcome.error_class;
    result.error = outcome.error;
    result.next_actions = outcome.next_actions;
    result.data["reprompt"] = outcome.reprompt;
    result.data["escalatedPorts"] = outcome.escalatedPorts;
  }
  persist_graph();
  record_audit("publish_output", actor, request.rationale, target_id,
               result.data);
  return result;
}

SessionManageResult SessionManager::archive(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string target_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  auto node_it = nodes_.find(target_id);
  if (node_it == nodes_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + target_id;
    return result;
  }
  const std::vector<std::string> children = graph_.children(target_id);
  if (!request.approved) {
    result.ok = false;
    result.needs_confirmation = true;
    result.error_class = "approval_required";
    result.error =
        "archiving session " + target_id + " requires user confirmation";
    result.next_actions = {
        "request approval",
        "retry with approved=true (archives descendants too)",
        "pass parentSessionId to re-parent children instead"};
    result.session_id = target_id;
    result.data = {{"children", children}};
    return result;
  }

  std::string mode = "subtree";
  std::vector<std::string> archived;
  if (!children.empty() && request.has_parent_session_id) {
    mode = "reparent";
    const std::string fallback_project = effective_project(target_id);
    for (const auto& child : children) {
      std::string error;
      if (graph_.set_parent(child, request.parent_session_id, &error)) {
        if (request.parent_session_id.empty()) {
          graph_.set_project(child, fallback_project, &error);
        }
        auto child_info = nodes_.find(child);
        if (child_info != nodes_.end()) {
          child_info->second.parent_id = request.parent_session_id;
          child_info->second.project_id = fallback_project;
        }
      }
    }
    refresh_depths();
  } else {
    archived = graph_.descendants(target_id);
    for (const auto& descendant : archived) {
      graph_.set_status(descendant, "archived");
      auto info = nodes_.find(descendant);
      if (info != nodes_.end()) {
        info->second.status = "archived";
      }
    }
  }
  graph_.set_status(target_id, "archived");
  if (auto* graph_node = graph_.find(target_id)) {
    graph_node->pinned = false;
  }
  node_it->second.status = "archived";
  auto session_it = sessions_.find(target_id);
  if (session_it != sessions_.end()) {
    session_it->second.append_label(session_it->second.active_leaf(),
                                    "archived by " + actor);
    std::string error;
    session_it->second.save(&error);
  }
  persist_graph();
  result.session_id = target_id;
  result.data = {{"status", "archived"}, {"mode", mode}, {"archived", archived}};
  record_audit("archive", actor, request.rationale, target_id, result.data);
  return result;
}

SessionManageResult SessionManager::move(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  auto node_it = nodes_.find(request.session_id);
  if (node_it == nodes_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + request.session_id;
    return result;
  }
  const std::string target_id = request.session_id;
  const std::string old_parent = node_it->second.parent_id;
  const std::string old_project = effective_project(target_id);
  const bool move_to_parent = request.has_source_session_id ||
                              request.has_parent_session_id;
  const std::string new_parent_id = request.has_source_session_id
                                        ? request.source_session_id
                                        : request.parent_session_id;

  if (move_to_parent && request.has_project_id) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error = "specify either a parent session or a project, not both";
    return result;
  }

  std::string new_project = old_project;
  if (move_to_parent) {
    const SessionNodeInfo* new_parent = nullptr;
    if (!new_parent_id.empty()) {
      const auto parent_it = nodes_.find(new_parent_id);
      if (parent_it == nodes_.end()) {
        result.ok = false;
        result.error_class = "session_not_found";
        result.error = "new parent not found: " + new_parent_id;
        return result;
      }
      if (new_parent_id == target_id ||
          is_descendant(target_id, new_parent_id)) {
        result.ok = false;
        result.error_class = "invalid_move";
        result.error = "cannot move a session below itself or its own descendant";
        result.next_actions = {"choose a parent outside the moved subtree"};
        return result;
      }
      new_parent = &parent_it->second;
    }
    const int new_depth = new_parent == nullptr ? 0 : new_parent->depth + 1;
    const int needed = new_depth + subtree_height(target_id);
    if (needed > options_.max_parent_depth) {
      result.ok = false;
      result.error_class = "session_depth_exceeded";
      result.error = "move would exceed the parent depth limit of " +
                     std::to_string(options_.max_parent_depth);
      result.next_actions = {"escalate to the user"};
      return result;
    }
    if (new_parent != nullptr && !node_it->second.scope.empty() &&
        !scope_within(node_it->second.scope, new_parent->scope) &&
        !request.approved) {
      result.ok = false;
      result.needs_confirmation = true;
      result.error_class = "scope_outside_parent";
      result.error =
          "the moved session scope is outside the new parent's scope";
      result.next_actions = {"confirm with the user", "retry with approved=true"};
      return result;
    }
    std::string error;
    if (!graph_.set_parent(target_id, new_parent_id, &error)) {
      result.ok = false;
      result.error_class = "invalid_move";
      result.error = error;
      return result;
    }
    if (new_parent == nullptr) {
      // Unparenting via an empty parentSessionId keeps the inherited project.
      if (!graph_.set_project(target_id, old_project, &error)) {
        result.ok = false;
        result.error_class = "invalid_move";
        result.error = error;
        return result;
      }
      new_project = old_project;
    } else {
      new_project = effective_project(new_parent_id);
    }
  } else if (request.has_project_id) {
    std::string error;
    if (!graph_.set_parent(target_id, "", &error) ||
        !graph_.set_project(target_id, request.project_id, &error)) {
      result.ok = false;
      result.error_class = "invalid_move";
      result.error = error;
      return result;
    }
    new_project = request.project_id;
  } else {
    // No destination: detach to the Workspace root.
    std::string error;
    if (!graph_.set_parent(target_id, "", &error) ||
        !graph_.set_project(target_id, "", &error)) {
      result.ok = false;
      result.error_class = "invalid_move";
      result.error = error;
      return result;
    }
    new_project.clear();
  }

  node_it->second.parent_id = graph_.find(target_id) == nullptr
                                  ? std::string()
                                  : graph_.find(target_id)->parentSessionId;
  node_it->second.project_id = new_project;
  refresh_depths();
  sync_node_from_graph(target_id);

  auto session_it = sessions_.find(target_id);
  if (session_it != sessions_.end()) {
    if (old_project != new_project) {
      session_it->second.append_project_move(old_project, new_project, actor);
    }
    if (old_parent != node_it->second.parent_id) {
      session_it->second.append_parent_change(old_parent,
                                              node_it->second.parent_id, actor);
    }
    session_it->second.header().projectId =
        node_it->second.parent_id.empty() ? new_project : "";
    // Keep the header in step with the graph: attach_root() reads it back
    // on reload, so a stale value would silently re-parent the session.
    session_it->second.header().parentSessionId = node_it->second.parent_id;
    std::string error;
    session_it->second.save(&error);
  }

  // Old parent loses the child; the new parent catches up on the latest
  // output (design §6.0.4 "移動").
  auto notify = [&](const std::string& parent_id, const std::string& text) {
    if (parent_id.empty() || parent_id == target_id) {
      return;
    }
    auto parent_it = sessions_.find(parent_id);
    if (parent_it == sessions_.end()) {
      return;
    }
    parent_it->second.append_session_input(text, target_id, "in.children");
    std::string error;
    parent_it->second.save(&error);
    graph_.wake(parent_id);
    sync_node_from_graph(parent_id);
  };
  if (old_parent != node_it->second.parent_id) {
    notify(old_parent, "[CHILD LEFT] " + target_id +
                           " was moved out of your subtree.");
    std::string catch_up = parent_summary(target_id);
    if (catch_up.empty()) {
      catch_up = "[new child] " + target_id + " (" + node_it->second.purpose + ")";
    } else {
      catch_up = "[CATCH-UP latest output] " + catch_up;
    }
    notify(node_it->second.parent_id, catch_up);
  }
  persist_graph();

  result.session_id = target_id;
  result.data = {{"parentSessionId", node_it->second.parent_id},
                 {"projectId", new_project},
                 {"depth", node_it->second.depth},
                 {"movedSubtree", graph_.descendants(target_id)}};
  record_audit("move", actor, request.rationale, target_id, result.data);
  return result;
}

SessionManageResult SessionManager::send(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  if (request.message.empty()) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error = "send requires a 'message'";
    return result;
  }
  auto it = sessions_.find(request.session_id);
  if (it == sessions_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + request.session_id;
    return result;
  }
  std::string reload_error;
  if (!reload_session_from_disk(request.session_id, &reload_error)) {
    result.ok = false;
    result.error_class = "session_reload_failed";
    result.error = reload_error;
    return result;
  }
  std::string content = request.message;
  nlohmann::json extra = nlohmann::json::object();
  if (!request.attachments.empty()) {
    extra["attachments"] = request.attachments;
    content += "\n\n[Attached files]\n";
    for (const auto& attachment : request.attachments) {
      content += "- " + attachment + "\n";
    }
  }
  it->second.append_session_input(content, current_session_id_,
                                  "in.instructions", 0, extra);
  std::string error;
  if (!it->second.save(&error)) {
    result.ok = false;
    result.error_class = "session_write_failed";
    result.error = error;
    return result;
  }
  std::string graph_error;
  graph_.set_input(request.session_id, "instructions", request.message,
                   current_session_id_, &graph_error, request.attachments);
  graph_.wake(request.session_id);
  sync_node_from_graph(request.session_id);
  persist_graph();
  result.session_id = request.session_id;
  result.data = {{"port", "in.instructions"}, {"woken", true}};
  record_audit("send", actor, request.rationale, request.session_id,
               {{"from", current_session_id_},
                {"message", request.message},
                {"attachments", request.attachments}});
  return result;
}

SessionManageResult SessionManager::connect(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string from = request.source_session_id.empty()
                               ? current_session_id_
                               : request.source_session_id;
  const std::string to = request.session_id;
  if (from.empty() || to.empty()) {
    result.ok = false;
    result.error_class = "invalid_arguments";
    result.error = "connect/disconnect require sessionId and sourceSessionId";
    result.next_actions = {"include both session ids"};
    return result;
  }
  if (request.action == "disconnect") {
    const bool removed = graph_.disconnect(from, request.from_port, to,
                                           request.to_port);
    if (!removed) {
      result.ok = false;
      result.error_class = "edge_not_found";
      result.error = "no matching connection";
      return result;
    }
    persist_graph();
    result.session_id = to;
    result.data = {{"edges", graph_.edges().size()}};
    record_audit("disconnect", actor, request.rationale, to, result.data);
    return result;
  }

  project::GraphEdge edge;
  edge.fromSession = from;
  edge.fromPort = request.from_port;
  edge.toSession = to;
  edge.toPort = request.to_port;
  edge.when = request.when.empty() ? "every_publish" : request.when;
  if (request.ports.is_object() && request.ports.contains("select") &&
      request.ports.at("select").is_array()) {
    for (const auto& item : request.ports.at("select")) {
      if (item.is_string()) {
        edge.select.push_back(item.get<std::string>());
      }
    }
  }
  std::string error;
  std::string warning;
  if (!graph_.connect(edge, &error, &warning)) {
    result.ok = false;
    result.error_class = "invalid_connection";
    result.error = error;
    result.next_actions = {"choose compatible ports",
                           "inspect ports with session_manage ports"};
    return result;
  }
  edges_.push_back({from, to});
  persist_graph();
  result.session_id = to;
  result.data = {{"from", edge.from_label()},
                 {"to", edge.to_label()},
                 {"when", edge.when},
                 {"edges", graph_.edges().size()}};
  if (!warning.empty()) {
    result.data["warning"] = warning;
  }
  record_audit("connect", actor, request.rationale, to, result.data);
  return result;
}

SessionManageResult SessionManager::handle_plan(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  project::SessionPlan plan;
  const project::PlanValidation validation =
      project::parse_session_plan(request.plan, &plan);
  if (!validation.ok) {
    result.ok = false;
    result.error_class = validation.error_class;
    result.error = validation.error;
    result.next_actions = validation.next_actions;
    result.data = {{"reprompt", true}};
    return result;
  }
  if (static_cast<int>(plan.sessions.size()) > options_.max_plan_sessions) {
    result.ok = false;
    result.error_class = "plan_too_large";
    result.error = "the plan has " + std::to_string(plan.sessions.size()) +
                   " sessions; the limit is " +
                   std::to_string(options_.max_plan_sessions);
    result.next_actions = {"merge related sessions", "raise the limit"};
    return result;
  }
  if (options_.plan_requires_confirmation && !request.approved) {
    result.ok = false;
    result.needs_confirmation = true;
    result.error_class = "approval_required";
    result.error =
        "the Session Plan needs user confirmation before sessions are created";
    result.next_actions = {"show the plan to the user",
                           "retry with approved=true"};
    result.data = {{"plan", plan.sessions.size()},
                   {"edges", plan.edges.size()}};
    return result;
  }

  std::string project_id;
  if (!request.project_id.empty()) {
    project_id = request.project_id;
    std::string error;
    if (!projects_.get(project_id, &error).has_value()) {
      const std::string goal = plan.goal.empty() ? request.goal : plan.goal;
      if (!projects_.create(goal.empty() ? "Session plan" : goal, goal,
                            &error, project_id)
               .has_value()) {
        result.ok = false;
        result.error_class = "project_write_failed";
        result.error = error;
        return result;
      }
    }
  } else if (!plan.goal.empty()) {
    std::string error;
    const auto created_project =
        projects_.create(plan.goal, plan.goal, &error);
    if (!created_project.has_value()) {
      result.ok = false;
      result.error_class = "project_write_failed";
      result.error = error;
      return result;
    }
    project_id = created_project->id;
  }

  std::vector<std::string> created_ids;
  nlohmann::json sessions_json = nlohmann::json::array();
  for (const auto& planned : plan.sessions) {
    SessionManageRequest create_request;
    create_request.action = "create";
    create_request.purpose = planned.purpose;
    create_request.scope = planned.scope;
    create_request.ports = planned.ports;
    create_request.has_parent_session_id = true;
    create_request.parent_session_id.clear();
    create_request.has_project_id = true;
    create_request.project_id = project_id;
    const SessionManageResult created = create(create_request, actor);
    if (!created.ok) {
      result.ok = false;
      result.error_class = created.error_class;
      result.error = "failed to create planned session: " + created.error;
      result.data = {{"created", sessions_json}};
      return result;
    }
    auto* graph_node = graph_.find(created.session_id);
    if (graph_node != nullptr) {
      graph_node->addedBy = "plan";
    }
    created_ids.push_back(created.session_id);
    sessions_json.push_back({{"sessionId", created.session_id},
                             {"purpose", planned.purpose},
                             {"scope", planned.scope}});
  }

  int connected = 0;
  for (const auto& planned_edge : plan.edges) {
    project::GraphEdge edge;
    edge.fromSession = created_ids.at(static_cast<std::size_t>(
        planned_edge.fromIndex));
    edge.fromPort = planned_edge.fromPort;
    edge.select = planned_edge.select;
    edge.toSession = created_ids.at(static_cast<std::size_t>(
        planned_edge.toIndex));
    edge.toPort = planned_edge.toPort;
    edge.when = planned_edge.when;
    std::string error;
    if (!graph_.connect(edge, &error)) {
      result.ok = false;
      result.error_class = "invalid_plan_edge";
      result.error = error;
      result.data = {{"created", sessions_json}};
      return result;
    }
    ++connected;
  }
  for (const auto& id : created_ids) {
    sync_node_from_graph(id);
  }
  persist_graph();

  result.session_id = created_ids.empty() ? std::string() : created_ids.front();
  result.data = {{"projectId", project_id},
                 {"sessions", sessions_json},
                 {"edges", connected}};
  record_audit("plan", actor, request.rationale, result.session_id,
               {{"projectId", project_id},
                {"sessions", created_ids.size()},
                {"edges", connected}});
  return result;
}

SessionManageResult SessionManager::handle_ports(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string target_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  project::SessionNode* graph_node = graph_.find(target_id);
  auto info_it = nodes_.find(target_id);
  if (graph_node == nullptr || info_it == nodes_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + target_id;
    return result;
  }

  if (request.action == "port_set") {
    if (request.port_name.empty()) {
      result.ok = false;
      result.error_class = "invalid_arguments";
      result.error = "port_set requires portName";
      return result;
    }
    std::string error;
    if (!graph_.set_input(target_id, request.port_name, request.port_value,
                          "user", &error)) {
      result.ok = false;
      result.error_class = "invalid_port_value";
      result.error = error;
      return result;
    }
    auto session_it = sessions_.find(target_id);
    if (session_it != sessions_.end()) {
      std::string reload_error;
      if (!reload_session_from_disk(target_id, &reload_error)) {
        result.ok = false;
        result.error_class = "session_reload_failed";
        result.error = reload_error;
        return result;
      }
      session_it->second.append_session_input(
          "[manual port input] " + request.port_name + " = " +
              request.port_value.dump(),
          "user", "in." + request.port_name);
      std::string save_error;
      session_it->second.save(&save_error);
    }
    sync_node_from_graph(target_id);
    persist_graph();
    result.session_id = target_id;
    result.data = {{"port", request.port_name},
                   {"missingRequired", graph_.missing_required(target_id)}};
    record_audit("port_set", actor, request.rationale, target_id, result.data);
    return result;
  }

  std::string error;
  if (request.ports.is_object()) {
    if (request.ports.contains("in")) {
      graph_node->inPorts = parse_port_list(request.ports.at("in"), &error);
    }
    if (request.ports.contains("out")) {
      graph_node->outPorts = parse_port_list(request.ports.at("out"), &error);
    }
    const auto remove_ports = [&](const char* key,
                                  std::vector<project::PortDefinition>* list) {
      if (!request.ports.contains(key) ||
          !request.ports.at(key).is_array()) {
        return;
      }
      for (const auto& item : request.ports.at(key)) {
        if (!item.is_string()) {
          continue;
        }
        const std::string name = item.get<std::string>();
        list->erase(std::remove_if(list->begin(), list->end(),
                                  [&](const project::PortDefinition& port) {
                                    return port.name == name;
                                  }),
                    list->end());
      }
    };
    remove_ports("removeIn", &graph_node->inPorts);
    remove_ports("removeOut", &graph_node->outPorts);
  }
  if (!error.empty()) {
    result.ok = false;
    result.error_class = "invalid_ports";
    result.error = error;
    return result;
  }
  graph_.recompute_broken_edges();
  int broken = 0;
  for (const auto& edge : graph_.edges()) {
    if (edge.broken &&
        (edge.fromSession == target_id || edge.toSession == target_id)) {
      ++broken;
    }
  }
  graph_node->attention = broken > 0;
  sync_node_from_graph(target_id);
  persist_graph();

  nlohmann::json ports = {{"in", nlohmann::json::array()},
                          {"out", nlohmann::json::array()}};
  for (const auto& port : graph_node->inPorts) {
    ports["in"].push_back(port.to_json());
  }
  for (const auto& port : graph_node->outPorts) {
    ports["out"].push_back(port.to_json());
  }
  result.session_id = target_id;
  result.data = {{"ports", ports}, {"brokenEdges", broken}};
  if (broken > 0) {
    result.data["warning"] =
        "some connections no longer match the ports; they are kept as "
        "disconnected edges";
  }
  record_audit("ports", actor, request.rationale, target_id, result.data);
  return result;
}

SessionManageResult SessionManager::handle_project(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  std::string error;
  const std::string action = request.action;
  if (action == "project_create") {
    const std::string title =
        request.title.empty() ? request.purpose : request.title;
    const auto created = projects_.create(title, request.goal, &error);
    if (!created.has_value()) {
      result.ok = false;
      result.error_class = "project_write_failed";
      result.error = error;
      return result;
    }
    result.data = {{"project", created->to_json()}};
    result.session_id = created->id;
  } else if (action == "project_get") {
    const auto found = projects_.get(request.project_id, &error);
    if (!found.has_value()) {
      result.ok = false;
      result.error_class = "project_not_found";
      result.error = error;
      return result;
    }
    result.data = {{"project", found->to_json()}};
    result.session_id = found->id;
  } else if (action == "project_list") {
    nlohmann::json items = nlohmann::json::array();
    for (const auto& item : projects_.ordered(&error)) {
      items.push_back(item.to_json());
    }
    result.data = {{"projects", items}};
  } else if (action == "project_update") {
    nlohmann::json fields = request.project.is_object()
                                ? request.project
                                : nlohmann::json::object();
    // Pinning is a user-only display setting (design §6.0.5).
    fields.erase("pinned");
    fields.erase("pinOrder");
    if (!request.title.empty()) fields["title"] = request.title;
    if (!request.goal.empty()) fields["goal"] = request.goal;
    if (!request.status.empty()) fields["status"] = request.status;
    if (!projects_.update(request.project_id, fields, &error)) {
      result.ok = false;
      result.error_class = "project_write_failed";
      result.error = error;
      return result;
    }
    result.data = {{"project", projects_.get(request.project_id)->to_json()}};
    result.session_id = request.project_id;
  } else if (action == "project_merge") {
    if (request.target_project_id.empty()) {
      result.ok = false;
      result.error_class = "invalid_arguments";
      result.error = "project_merge requires targetProjectId";
      return result;
    }
    if (!projects_.merge(request.project_id, request.target_project_id,
                         &error)) {
      result.ok = false;
      result.error_class = "project_merge_failed";
      result.error = error;
      return result;
    }
    for (const auto& root : graph_.in_project(request.project_id)) {
      graph_.set_project(root, request.target_project_id);
      sync_node_from_graph(root);
    }
    persist_graph();
    result.data = {{"merged", request.project_id},
                   {"into", request.target_project_id}};
    result.session_id = request.target_project_id;
  } else if (action == "project_archive") {
    if (!projects_.archive(request.project_id, &error)) {
      result.ok = false;
      result.error_class = "project_archive_failed";
      result.error = error;
      return result;
    }
    result.data = {{"projectId", request.project_id}, {"status", "archived"}};
    result.session_id = request.project_id;
  } else {
    result.ok = false;
    result.error_class = "unknown_action";
    result.error = "unknown project action: " + action;
  }
  record_audit(action, actor, request.rationale, result.session_id,
               result.data);
  return result;
}

SessionManageResult SessionManager::handle_lifecycle(
    const SessionManageRequest& request, const std::string& actor) {
  SessionManageResult result;
  const std::string target_id =
      request.session_id.empty() ? current_session_id_ : request.session_id;
  if (request.action == "replan") {
    if (request.project_id.empty()) {
      result.ok = false;
      result.error_class = "invalid_arguments";
      result.error = "replan requires projectId";
      return result;
    }
    nlohmann::json items = nlohmann::json::array();
    std::vector<std::string> ids;
    for (const auto& root : graph_.in_project(request.project_id)) {
      ids.push_back(root);
      for (const auto& child : graph_.descendants(root)) {
        ids.push_back(child);
      }
    }
    for (const auto& id : ids) {
      const SessionNodeInfo* info = node(id);
      const project::SessionNode* graph_node = graph_.find(id);
      if (info == nullptr || graph_node == nullptr) {
        continue;
      }
      items.push_back({{"sessionId", id},
                       {"purpose", info->purpose},
                       {"status", graph_node->status},
                       {"scope", graph_node->scope},
                       {"outputVersion", graph_node->outputVersion},
                       {"symbol", graph_.status_symbol(id)}});
    }
    std::vector<std::string> suggestions;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      for (std::size_t j = i + 1; j < ids.size(); ++j) {
        const auto* left = graph_.find(ids[i]);
        const auto* right = graph_.find(ids[j]);
        if (left != nullptr && right != nullptr && !left->scope.empty() &&
            left->scope == right->scope) {
          suggestions.push_back("merge " + ids[i] + " and " + ids[j] +
                                " (same scope)");
        }
      }
    }
    for (const auto& id : ids) {
      const auto* graph_node = graph_.find(id);
      if (graph_node != nullptr && graph_node->status == "idle") {
        suggestions.push_back("mark " + id + " dormant or send new work");
      }
    }
    if (ids.empty()) {
      suggestions.push_back("create the first session for this project");
    }
    result.session_id = request.project_id;
    result.data = {{"projectId", request.project_id},
                   {"sessions", items},
                   {"suggestions", suggestions}};
    record_audit("replan", actor, request.rationale, request.project_id,
                 {{"sessions", ids.size()},
                  {"suggestions", suggestions.size()}});
    return result;
  }
  if (request.action == "complete_project") {
    const auto found = projects_.get(request.project_id);
    if (!found.has_value()) {
      result.ok = false;
      result.error_class = "project_not_found";
      result.error = "project not found: " + request.project_id;
      return result;
    }
    std::vector<std::string> dormant;
    for (const auto& root : graph_.in_project(request.project_id)) {
      dormant.push_back(root);
      for (const auto& child : graph_.descendants(root)) {
        dormant.push_back(child);
      }
    }
    for (const auto& id : dormant) {
      graph_.set_status(id, "dormant");
      auto info = nodes_.find(id);
      if (info != nodes_.end()) {
        info->second.status = "dormant";
      }
    }
    projects_.update(request.project_id, {{"status", "completed"}});
    persist_graph();
    result.session_id = request.project_id;
    result.data = {{"projectId", request.project_id},
                   {"status", "completed"},
                   {"dormant", dormant}};
    record_audit("complete_project", actor, request.rationale,
                 request.project_id, result.data);
    return result;
  }

  if (target_id.empty() || nodes_.find(target_id) == nodes_.end()) {
    result.ok = false;
    result.error_class = "session_not_found";
    result.error = "session not found: " + target_id;
    return result;
  }
  if (request.action == "mark_idle" || request.action == "idle") {
    graph_.set_status(target_id, "idle");
    sync_node_from_graph(target_id);
    bool stale = true;
    if (const auto* graph_node = graph_.find(target_id)) {
      const auto summary = graph_node->outValues.find("summary");
      if (summary != graph_node->outValues.end() &&
          summary->second.version > 0) {
        stale = false;
        for (const auto& [name, value] : graph_node->outValues) {
          if (name != "summary" && value.version > summary->second.version) {
            stale = true;
          }
        }
      }
    }
    result.session_id = target_id;
    result.data = {{"status", "idle"}, {"publishPrompt", stale}};
    if (!effective_project(target_id).empty()) {
      result.data["replanSuggested"] = true;
    }
    if (stale) {
      const std::string prompt =
          "You are going idle. Publish your current summary with "
          "publish_output so downstream sessions see the latest state.";
      auto session_it = sessions_.find(target_id);
      if (session_it != sessions_.end()) {
        session_it->second.append_session_input(prompt, "harness",
                                                "in.instructions");
        std::string error;
        session_it->second.save(&error);
      }
      result.data["prompt"] = prompt;
    }
  } else if (request.action == "mark_dormant" ||
             request.action == "dormant") {
    graph_.set_status(target_id, "dormant");
    sync_node_from_graph(target_id);
    result.session_id = target_id;
    result.data = {{"status", "dormant"}};
  } else if (request.action == "wake") {
    graph_.wake(target_id);
    sync_node_from_graph(target_id);
    result.session_id = target_id;
    result.data = {{"status", "active"}};
  } else if (request.action == "seen") {
    graph_.mark_seen(target_id);
    sync_node_from_graph(target_id);
    result.session_id = target_id;
    result.data = {{"unread", false}};
  }
  persist_graph();
  record_audit(request.action, actor, request.rationale, target_id,
               result.data);
  return result;
}

}  // namespace kantoku::supervisor
