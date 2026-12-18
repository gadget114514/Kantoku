#include "core/tools/supervisor_tools.h"

#include <algorithm>
#include <optional>
#include <sstream>
#include <utility>

#include "core/exec/projection.h"
#include "core/supervisor/types.h"
#include "platform/platform.h"

namespace kantoku::tools {
namespace {

using supervisor::ErrorInfo;
using supervisor::SessionManageRequest;
using supervisor::SessionManageResult;

std::string json_string(const nlohmann::json& arguments, const char* key) {
  if (!arguments.is_object() || !arguments.contains(key) ||
      !arguments.at(key).is_string()) {
    return {};
  }
  return arguments.at(key).get<std::string>();
}

std::vector<std::string> json_strings(const nlohmann::json& arguments,
                                      const char* key) {
  std::vector<std::string> values;
  if (!arguments.is_object() || !arguments.contains(key) ||
      !arguments.at(key).is_array()) {
    return values;
  }
  for (const auto& item : arguments.at(key)) {
    if (item.is_string()) {
      values.push_back(item.get<std::string>());
    }
  }
  return values;
}

std::optional<int> json_int(const nlohmann::json& arguments, const char* key) {
  if (!arguments.is_object() || !arguments.contains(key) ||
      !arguments.at(key).is_number()) {
    return std::nullopt;
  }
  return arguments.at(key).get<int>();
}

ToolResult normalized_failure(const ErrorInfo& error) {
  return ToolResult::failure(error.summary, error.error_class,
                             error.next_actions);
}

ToolResult exec_tool(const nlohmann::json& arguments,
                     const ToolContext& context,
                     const SupervisorToolDeps& deps) {
  const std::string command = json_string(arguments, "command");
  if (command.empty()) {
    return normalized_failure({"invalid_arguments",
                               "exec requires a non-empty 'command'",
                               {"provide a read-only command"}});
  }
  // Best-effort: refuse commands that spell out the private secrets folder.
  if (platform::text_mentions_private_dir(command)) {
    return normalized_failure(
        {"permission_denied", "command mentions the private secrets folder",
         {"use the catalog/settings UI to manage API keys"}});
  }
  int timeout = json_int(arguments, "timeout_ms").value_or(
      deps.exec_default_timeout_ms);
  timeout = std::max(1, std::min(timeout, deps.exec_max_timeout_ms));
  if (deps.process_runner == nullptr) {
    return normalized_failure(
        {"exec_unavailable", "no process runner is configured",
         {"use dispatch to delegate the work"}});
  }

  std::filesystem::path workspace = context.workspace;
  if (workspace.empty()) {
    workspace = deps.workspace;
  }
  exec::ProcessRequest request =
      exec::make_shell_request(command, workspace, {}, timeout);
  request.timeout_ms = timeout;
  const exec::ProcessResult result = deps.process_runner->run(request);

  if (!result.spawned()) {
    return normalized_failure(
        {"process_spawn_failed",
         result.error.empty() ? "failed to start the command" : result.error,
         {"check the command", "use dispatch instead"}});
  }
  const std::string combined = result.std_out + result.std_err;
  exec::ProjectionOptions projection;
  projection.max_bytes = 4096;
  const exec::ProjectedOutput projected =
      exec::project_output(combined, projection);
  if (result.timed_out()) {
    return normalized_failure(
        {"timeout",
         "command timed out after " + std::to_string(timeout) + " ms",
         {"raise timeout_ms up to the maximum", "delegate long work with dispatch"}});
  }
  if (result.exit_code != 0) {
    ErrorInfo error;
    error.error_class = "command_exit_nonzero";
    error.summary = "command exited with code " +
                    std::to_string(result.exit_code) + "\n" + projected.text;
    error.next_actions = {"inspect the output", "use dispatch for repairs"};
    return normalized_failure(error);
  }
  return ToolResult::success(projected.text.empty() ? "(no output)"
                                                    : projected.text);
}

ToolResult task_manage_tool(const nlohmann::json& arguments,
                            const SupervisorToolDeps& deps) {
  if (deps.runtime == nullptr) {
    return normalized_failure({"runtime_unavailable",
                               "no task runtime is configured",
                               {"report the configuration problem to the user"}});
  }
  const std::string action = json_string(arguments, "action");
  std::string error;

  if (action == "create") {
    const std::string title = json_string(arguments, "title");
    if (title.empty()) {
      return normalized_failure({"invalid_arguments",
                                 "task_manage create requires 'title'",
                                 {"provide a title"}});
    }
    const auto depends_on = json_strings(arguments, "dependsOn");
    const auto created = deps.runtime->create_task(title, depends_on, &error);
    if (created.id.empty()) {
      return normalized_failure(
          {"task_create_failed", error.empty() ? "failed to create task" : error,
           {"inspect the task store"}});
    }
    return ToolResult::success(
        nlohmann::json{{"id", created.id}, {"title", created.title},
                       {"status", std::string(task::to_string(created.status))}}
            .dump());
  }

  if (action == "list") {
    nlohmann::json tasks = nlohmann::json::array();
    for (const auto& item : deps.runtime->list_tasks()) {
      tasks.push_back({{"id", item.id},
                       {"title", item.title},
                       {"status", std::string(task::to_string(item.status))},
                       {"dependsOn", item.depends_on}});
    }
    return ToolResult::success(tasks.dump());
  }

  const std::string id = json_string(arguments, "id");
  if (id.empty()) {
    return normalized_failure({"invalid_arguments",
                               "task_manage '" + action + "' requires 'id'",
                               {"include the task id"}});
  }

  if (action == "get") {
    const auto found = deps.runtime->get_task(id);
    if (!found.has_value()) {
      return normalized_failure({"task_not_found", "task not found: " + id,
                                 {"check task_manage list"}});
    }
    return ToolResult::success(task::task_to_json(*found).dump());
  }

  if (action == "retry") {
    if (!deps.runtime->retry_task(id, &error)) {
      return normalized_failure(
          {"task_retry_failed", error.empty() ? "failed to retry task" : error,
           {"inspect the task", "dispatch it again"}});
    }
    return ToolResult::success("task " + id + " queued for retry");
  }

  if (action == "cancel") {
    if (!deps.runtime->update_task_status(id, task::TaskStatus::Cancelled,
                                         &error)) {
      return normalized_failure(
          {"task_cancel_failed", error.empty() ? "failed to cancel task" : error,
           {"inspect the task"}});
    }
    return ToolResult::success("task " + id + " cancelled");
  }

  if (action == "update") {
    const std::string status_text = json_string(arguments, "status");
    if (status_text.empty()) {
      return normalized_failure({"invalid_arguments",
                                 "task_manage update requires 'status'",
                                 {"provide status"}});
    }
    const auto status = task::parse_status(status_text);
    if (!status.has_value()) {
      return normalized_failure({"invalid_arguments",
                                 "unknown task status: " + status_text,
                                 {"use a valid task status"}});
    }
    if (!deps.runtime->update_task_status(id, *status, &error)) {
      return normalized_failure(
          {"task_update_failed", error.empty() ? "failed to update task" : error,
           {"inspect the task state"}});
    }
    return ToolResult::success("task " + id + " -> " + status_text);
  }

  return normalized_failure({"unknown_action",
                             "unknown task_manage action: " + action,
                             {"use create, update, retry, cancel, get or list"}});
}

ToolResult dispatch_tool(const nlohmann::json& arguments,
                         const SupervisorToolDeps& deps) {
  if (deps.runtime == nullptr) {
    return normalized_failure({"runtime_unavailable",
                               "no worker runtime is configured",
                               {"report the configuration problem to the user"}});
  }
  supervisor::DispatchRequest request;
  request.task_ids = json_strings(arguments, "taskIds");
  request.worker = json_string(arguments, "worker");
  request.model = json_string(arguments, "model");
  if (request.task_ids.empty()) {
    return normalized_failure({"invalid_arguments",
                               "dispatch requires a non-empty 'taskIds' array",
                               {"list ready tasks with task_manage list"}});
  }
  std::string error;
  const auto jobs = deps.runtime->dispatch(request, &error);
  if (jobs.empty()) {
    return normalized_failure(
        {"dispatch_failed", error.empty() ? "no jobs were started" : error,
         {"check the task status", "task_manage list"}});
  }
  nlohmann::json value = nlohmann::json::array();
  for (const auto& job : jobs) {
    value.push_back({{"jobId", job.id},
                     {"taskId", job.task_id},
                     {"state", std::string(supervisor::job_state_name(job.state))}});
  }
  return ToolResult::success(value.dump());
}

ToolResult resolve_tool(const nlohmann::json& arguments,
                        const SupervisorToolDeps& deps) {
  if (deps.runtime == nullptr) {
    return normalized_failure({"runtime_unavailable",
                               "no task runtime is configured", {}});
  }
  const std::string id = json_string(arguments, "escalationId");
  const std::string answer = json_string(arguments, "answer");
  const std::string rationale = json_string(arguments, "rationale");
  if (id.empty() || answer.empty() || rationale.empty()) {
    return normalized_failure(
        {"invalid_arguments",
         "resolve requires escalationId, answer and rationale",
         {"answer the escalation with a rationale"}});
  }
  std::string error;
  if (!deps.runtime->resolve_escalation(id, answer, rationale, &error)) {
    return normalized_failure(
        {"resolve_failed", error.empty() ? "failed to answer escalation" : error,
         {"check the escalation id"}});
  }
  return ToolResult::success("escalation " + id + " answered");
}

ToolResult memory_tool(const nlohmann::json& arguments,
                       const SupervisorToolDeps& deps) {
  const std::string action = json_string(arguments, "action");
  if (action.empty()) {
    return normalized_failure({"invalid_arguments",
                               "memory requires action='query'",
                               {"use the query subcommand"}});
  }
  if (action != "query") {
    return normalized_failure(
        {"invalid_arguments",
         "unknown memory action: " + action + " (expected 'query')",
         {"use the query subcommand"}});
  }
  if (deps.recall == nullptr) {
    return normalized_failure({"memory_unavailable",
                               "no memory index is configured",
                               {"continue without memory"}});
  }
  const std::string query = json_string(arguments, "query");
  if (query.empty()) {
    return normalized_failure({"invalid_arguments",
                               "memory query requires 'query'",
                               {"provide a query"}});
  }
  recall::RecallQuery recall_query;
  recall_query.text = query;
  recall_query.task_id = json_string(arguments, "taskId");
  recall_query.limit = static_cast<std::size_t>(
      std::max(1, json_int(arguments, "limit").value_or(5)));
  const recall::RecallResult result = deps.recall->search(recall_query);
  if (result.fragments.empty()) {
    return ToolResult::success("(no matching memory)");
  }
  std::ostringstream out;
  for (const auto& fragment : result.fragments) {
    out << "[" << fragment.source_id << "] " << fragment.path << ":"
        << fragment.start_line << "-" << fragment.end_line << "\n"
        << fragment.text << "\n---\n";
  }
  return ToolResult::success(supervisor::truncate_bytes(out.str(), 4096));
}

ToolResult session_manage_tool(const nlohmann::json& arguments,
                               const SupervisorToolDeps& deps) {
  if (deps.sessions == nullptr) {
    return normalized_failure({"session_manager_unavailable",
                               "no session manager is configured",
                               {"continue in the current session"}});
  }
  SessionManageRequest request = SessionManageRequest::from_json(arguments);
  const std::string rationale = json_string(arguments, "rationale");
  const SessionManageResult result =
      deps.sessions->handle(request, "supervisor", rationale);
  if (result.needs_confirmation) {
    return ToolResult::failure(result.error, "approval_required",
                               result.next_actions);
  }
  if (!result.ok) {
    return ToolResult::failure(result.error, result.error_class,
                               result.next_actions);
  }
  nlohmann::json value = result.data;
  value["sessionId"] = result.session_id;
  return ToolResult::success(value.dump());
}

nlohmann::json parameters(std::initializer_list<const char*> properties) {
  nlohmann::json value = {{"type", "object"},
                          {"properties", nlohmann::json::object()},
                          {"additionalProperties", false}};
  for (const char* name : properties) {
    value["properties"][name] = {{"type", "string"}};
  }
  return value;
}

}  // namespace

std::vector<ToolDefinition> make_supervisor_tools(SupervisorToolDeps deps) {
  std::vector<ToolDefinition> tools;

  ToolDefinition exec;
  exec.name = "exec";
  exec.side_effects = true;
  exec.description =
      "Run a short read-only investigation command (max 15s by default). "
      "Writes, builds, installs and destructive commands are rejected; use "
      "dispatch for those.";
  exec.parameters = {
      {"type", "object"},
      {"properties",
       {{"command", {{"type", "string"},
                     {"description", "Read-only shell command."}}},
        {"timeout_ms", {{"type", "integer"},
                        {"description", "Timeout in ms (clamped by the harness)."}}}}},
      {"required", nlohmann::json::array({"command"})},
      {"additionalProperties", false}};
  exec.handler = [deps](const nlohmann::json& arguments,
                        const ToolContext& context) {
    return exec_tool(arguments, context, deps);
  };
  tools.push_back(std::move(exec));

  ToolDefinition task_manage;
  task_manage.name = "task_manage";
  task_manage.description =
      "Create, inspect, update, retry or cancel Task / Card entries.";
  task_manage.parameters = {
      {"type", "object"},
      {"properties",
       {{"action", {{"type", "string"},
                    {"enum", nlohmann::json::array(
                                 {"create", "update", "retry", "cancel", "get",
                                  "list"})}}},
        {"id", {{"type", "string"}}},
        {"title", {{"type", "string"}}},
        {"status", {{"type", "string"}}},
        {"dependsOn", {{"type", "array"},
                       {"items", {{"type", "string"}}}}}}},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
  task_manage.handler = [deps](const nlohmann::json& arguments,
                               const ToolContext&) {
    return task_manage_tool(arguments, deps);
  };
  tools.push_back(std::move(task_manage));

  ToolDefinition dispatch;
  dispatch.name = "dispatch";
  dispatch.description =
      "Hand one or more Task ids to worker sessions in parallel. This is the "
      "only way to perform edits, builds or long-running commands.";
  dispatch.parameters = {
      {"type", "object"},
      {"properties",
       {{"taskIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"worker", {{"type", "string"}}},
        {"model", {{"type", "string"}}}}},
      {"required", nlohmann::json::array({"taskIds"})},
      {"additionalProperties", false}};
  dispatch.handler = [deps](const nlohmann::json& arguments,
                            const ToolContext&) {
    return dispatch_tool(arguments, deps);
  };
  tools.push_back(std::move(dispatch));

  ToolDefinition resolve;
  resolve.name = "resolve";
  resolve.description =
      "Answer an open escalation with a decision and a rationale.";
  resolve.parameters = parameters({"escalationId", "answer", "rationale"});
  resolve.parameters["required"] =
      nlohmann::json::array({"escalationId", "answer", "rationale"});
  resolve.handler = [deps](const nlohmann::json& arguments,
                           const ToolContext&) {
    return resolve_tool(arguments, deps);
  };
  tools.push_back(std::move(resolve));

  ToolDefinition memory;
  memory.name = "memory";
  memory.description =
      "Search past session memory and worker logs for relevant context "
      "with action='query'.";
  memory.parameters = {
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", nlohmann::json::array({"query"})},
          {"description", "Subcommand: query."}}},
        {"query", {{"type", "string"}}},
        {"taskId", {{"type", "string"}}},
        {"limit", {{"type", "integer"}, {"minimum", 1}}}}},
      {"required", nlohmann::json::array({"action", "query"})},
      {"additionalProperties", false}};
  memory.handler = [deps](const nlohmann::json& arguments,
                          const ToolContext&) {
    return memory_tool(arguments, deps);
  };
  tools.push_back(std::move(memory));

  ToolDefinition session_manage;
  session_manage.name = "session_manage";
  session_manage.description =
      "Manage the Session graph: create/fork/branch/switch/move sessions, "
      "connect or disconnect ports, publish output, plan a goal-bearing "
      "Project into sessions, define ports, manage projects, or update the "
      "session lifecycle.  Only minimal arguments are needed; the harness "
      "builds the initial context and validates the graph.";
  session_manage.parameters = {
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", nlohmann::json::array(
                       {"create", "fork", "branch", "switch", "rename",
                        "publish_output", "archive", "move", "send", "connect",
                        "disconnect", "plan", "ports", "port_set",
                        "project_create", "project_get", "project_list",
                        "project_update", "project_merge", "project_archive",
                        "mark_idle", "mark_dormant", "wake", "seen",
                        "complete_project", "replan"})}}},
        {"purpose", {{"type", "string"}}},
        {"taskIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"sessionId", {{"type", "string"}}},
        {"sourceSessionId", {{"type", "string"}}},
        {"entryId", {{"type", "string"}}},
        {"projectId", {{"type", "string"}}},
        {"parentSessionId", {{"type", "string"}}},
        {"targetProjectId", {{"type", "string"}}},
        {"title", {{"type", "string"}}},
        {"goal", {{"type", "string"}}},
        {"status", {{"type", "string"}}},
        {"message", {{"type", "string"}}},
        {"fromPort", {{"type", "string"}}},
        {"toPort", {{"type", "string"}}},
        {"portName", {{"type", "string"}}},
        {"portValue", nlohmann::json::object()},
        {"when", {{"type", "string"}}},
        {"scope", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"output", {{"type", "object"}}},
        {"ports", {{"type", "object"}}},
        {"plan", {{"type", "object"}}},
        {"project", {{"type", "object"}}},
        {"approved", {{"type", "boolean"}}},
        {"rationale", {{"type", "string"}}}}},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
  session_manage.handler = [deps](const nlohmann::json& arguments,
                                  const ToolContext&) {
    return session_manage_tool(arguments, deps);
  };
  tools.push_back(std::move(session_manage));

  return tools;
}

void register_supervisor_tools(ToolRegistry& registry,
                               SupervisorToolDeps deps) {
  for (auto& tool : make_supervisor_tools(std::move(deps))) {
    registry.add(std::move(tool));
  }
}

}  // namespace kantoku::tools
