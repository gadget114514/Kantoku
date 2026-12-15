#include "core/supervisor/supervisor_loop.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sstream>
#include <thread>
#include <utility>

#include "core/supervisor/tool_set.h"
#include "platform/platform.h"

namespace kantoku::supervisor {
namespace {

void add_usage(llm::Usage& total, const llm::Usage& usage) {
  total.input_tokens += usage.input_tokens;
  total.output_tokens += usage.output_tokens;
  total.cache_read_input_tokens += usage.cache_read_input_tokens;
  total.cache_creation_input_tokens += usage.cache_creation_input_tokens;
}

std::string json_string(const nlohmann::json& value, const char* key) {
  if (!value.is_object() || !value.contains(key) || !value.at(key).is_string()) {
    return {};
  }
  return value.at(key).get<std::string>();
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

std::string elapsed_label(std::int64_t started_ms) {
  if (started_ms <= 0) {
    return {};
  }
  const std::int64_t seconds =
      std::max<std::int64_t>(0, (now_millis() - started_ms) / 1000);
  char buffer[32];
  const auto minutes = seconds / 60;
  const auto rest = seconds % 60;
  std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld",
                static_cast<long long>(minutes), static_cast<long long>(rest));
  return buffer;
}

bool job_active(const WorkerJob& job) {
  return job.state == JobState::Running || job.state == JobState::Queued;
}

std::optional<nlohmann::json> extract_json_object(const std::string& text) {
  const std::size_t start = text.find('{');
  const std::size_t end = text.rfind('}');
  if (start == std::string::npos || end == std::string::npos || end < start) {
    return std::nullopt;
  }
  try {
    return nlohmann::json::parse(text.substr(start, end - start + 1));
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

int distinct_task_groups(const std::vector<task::Task>& tasks) {
  std::vector<std::string> groups;
  for (const auto& item : tasks) {
    if (task::is_terminal(item.status)) {
      continue;
    }
    std::string group = item.project_id.value_or("");
    if (group.empty() && !item.labels.empty()) {
      group = item.labels.front();
    }
    if (group.empty()) {
      group = "default";
    }
    if (std::find(groups.begin(), groups.end(), group) == groups.end()) {
      groups.push_back(group);
    }
  }
  return static_cast<int>(groups.size());
}

const char* kDefaultSystemPrompt =
    "You are the Kantoku Supervisor. You plan, delegate and unblock; you do "
    "not implement.\n"
    "Every turn you receive a compact SUPERVISOR BRIEF with the current tasks, "
    "running workers, escalations, triage and usage.\n"
    "Return EXACTLY ONE action per turn:\n"
    "- a single tool call: exec, task_manage, dispatch, resolve, memory_query "
    "or session_manage, or\n"
    "- a final text report (no tool call) when the work is done or blocked.\n"
    "Rules enforced by the harness:\n"
    "- You have no write/edit tools. Delegate edits, builds and long commands "
    "with dispatch.\n"
    "- exec is for short read-only investigation only (default 15s).\n"
    "- Do not poll: while workers run the harness sleeps and wakes you on "
    "completion, failure, escalation or triage.\n"
    "- Keep worker output out of your own reasoning; use the projected results "
    "from the brief and events.\n";

}  // namespace

std::string_view stop_reason_name(SupervisorStopReason reason) {
  switch (reason) {
    case SupervisorStopReason::Final:
      return "final";
    case SupervisorStopReason::MaxTurns:
      return "max_turns";
    case SupervisorStopReason::RepeatedAction:
      return "repeated_action";
    case SupervisorStopReason::BudgetExceeded:
      return "budget_exceeded";
    case SupervisorStopReason::Escalated:
      return "escalated";
    case SupervisorStopReason::ProtocolFailure:
      return "protocol_failure";
    case SupervisorStopReason::IdleTimeout:
      return "idle_timeout";
    case SupervisorStopReason::Error:
      return "error";
  }
  return "error";
}

SupervisorLoop::SupervisorLoop(SupervisorLoopDeps deps,
                               SupervisorLoopOptions options,
                               SupervisorLimits limits)
    : deps_(deps),
      options_(std::move(options)),
      limits_(limits),
      guard_(ExecGuardOptions{15000, 30000, limits.max_consecutive_investigation}) {
  if (options_.harness.has_value()) {
    if (options_.harness->permissions.write != harness::WritePermission::None) {
      policy_.set("write", PolicyDecision::Allow,
                  "scoped supervisor file editing");
      policy_.set("edit", PolicyDecision::Allow,
                  "scoped supervisor file editing");
    }
    if (options_.harness->permissions.exec == harness::ExecPermission::None) {
      policy_.set("exec", PolicyDecision::Deny,
                  "the supervisor harness disables exec");
    }
    policy_.set("wait", PolicyDecision::Allow,
                "waiting on dispatched work is blocking, not polling");
    policy_.set("status", PolicyDecision::Allow, "read-only work status");
  }
  hancho_ = deps_.hancho;
  if (hancho_ == nullptr) {
    hancho::HanchoSettings settings = hancho::resolve_hancho_settings(
        options_.workspace, options_.data_dir, options_.hancho_mode,
        options_.hancho_data_dir);
    if (settings.enabled) {
      hancho::HanchoCommandRunner runner = deps_.hancho_runner;
      if (!runner) {
        if (settings.cli_path.empty()) {
          settings.cli_path = hancho::find_hancho_cli();
        }
        if (!settings.cli_path.empty()) {
          hancho_process_runner_ = exec::make_process_runner();
          runner = hancho::make_cli_runner(*hancho_process_runner_,
                                           settings.cli_path, settings.data_dir);
        }
      }
      owned_hancho_ = std::make_unique<hancho::HanchoBridge>(
          std::move(settings), std::move(runner));
      hancho_ = owned_hancho_.get();
    }
  }
}

void SupervisorLoop::steer(std::string text) {
  steering_.push_back(std::move(text));
}

void SupervisorLoop::follow_up(std::string text) {
  followups_.push_back(std::move(text));
}

std::string SupervisorLoop::build_system_prompt() const {
  std::string prompt;
  if (options_.harness.has_value() &&
      !options_.harness->system_prefix.empty()) {
    prompt = options_.harness->system_prefix;
    if (!options_.system_prompt.empty()) {
      prompt += "\n";
      prompt += options_.system_prompt;
    }
    return prompt;
  }
  prompt = kDefaultSystemPrompt;
  if (!options_.system_prompt.empty()) {
    prompt += "\n";
    prompt += options_.system_prompt;
  }
  if (!options_.workspace.empty()) {
    prompt += "\nWorkspace: " + options_.workspace.string() + "\n";
  }
  return prompt;
}

std::vector<llm::LlmTool> SupervisorLoop::harness_tool_definitions() const {
  std::vector<llm::LlmTool> result;
  if (!options_.harness.has_value()) {
    return result;
  }
  for (const auto& definition : options_.harness->tools.definitions()) {
    if (options_.harness->permissions.write_scope_empty &&
        (definition.name == "write" || definition.name == "edit")) {
      continue;
    }
    result.push_back(definition);
  }
  for (const auto& definition : supervisor_tool_definitions()) {
    if (definition.name != "wait" && definition.name != "status") {
      continue;
    }
    const bool exists =
        std::any_of(result.begin(), result.end(),
                    [&](const llm::LlmTool& tool) {
                      return tool.name == definition.name;
                    });
    if (!exists) {
      result.push_back(definition);
    }
  }
  return result;
}

ProtocolSchema SupervisorLoop::protocol_schema() const {
  if (options_.harness.has_value()) {
    return supervisor_protocol_schema(
        options_.harness->permissions.write != harness::WritePermission::None &&
        !options_.harness->permissions.write_scope_empty);
  }
  ProtocolSchema protocol;
  if (hancho_ != nullptr && hancho_->enabled()) {
    protocol.allowed_tools.push_back("taskqueue_wait");
    protocol.allowed_tools.push_back("bt_wait");
    protocol.allowed_tools.push_back("hancho_query");
  }
  return protocol;
}

IWorkBackend* SupervisorLoop::select_backend(const std::string& requested,
                                             std::string* error) const {
  return select_work_backend(deps_.work_backends, requested, error);
}

std::string SupervisorLoop::execute_work_tool(
    const std::string& name, const nlohmann::json& arguments) {
  if (name == "dispatch") {
    DispatchRequest request;
    request.backend = json_string(arguments, "backend");
    request.goal = json_string(arguments, "goal");
    request.title = json_string(arguments, "title");
    request.queue = json_string(arguments, "queue");
    request.bt = json_string(arguments, "bt");
    request.worker = json_string(arguments, "worker");
    request.model = json_string(arguments, "model");
    request.session_id = options_.current_session_id;
    request.task_ids = json_strings(arguments, "taskIds");

    std::string error;
    IWorkBackend* backend = select_backend(request.backend, &error);
    if (backend == nullptr) {
      return "ERROR (backend_unavailable): " + error;
    }
    const WorkRef ref = backend->dispatch(request, &error);
    if (ref.id.empty()) {
      return "ERROR (dispatch_failed): " +
             (error.empty() ? "the backend started no work" : error);
    }
    dispatched_refs_.push_back(ref);
    return "DISPATCHED [" + ref.backend + "] " + ref.id;
  }

  if (name == "wait") {
    int timeout_sec = 0;
    if (arguments.is_object() && arguments.contains("timeout_sec") &&
        arguments.at("timeout_sec").is_number()) {
      timeout_sec = arguments.at("timeout_sec").get<int>();
    }
    if (timeout_sec <= 0) {
      return "ERROR (invalid_arguments): wait requires a positive timeout_sec";
    }
    std::vector<std::string> ids = json_strings(arguments, "ids");
    const std::string requested = json_string(arguments, "backend");

    std::vector<WorkRef> refs;
    for (const auto& ref : dispatched_refs_) {
      if (!requested.empty() && ref.backend != requested) {
        continue;
      }
      if (!ids.empty() &&
          std::find(ids.begin(), ids.end(), ref.id) == ids.end()) {
        continue;
      }
      refs.push_back(ref);
    }
    if (refs.empty()) {
      return "No matching dispatched work to wait for.";
    }

    std::vector<SupervisorEvent> events;
    for (std::size_t index = 0; index < deps_.work_backends.size(); ++index) {
      IWorkBackend* backend = deps_.work_backends[index];
      if (backend == nullptr) {
        continue;
      }
      std::vector<WorkRef> group;
      for (const auto& ref : refs) {
        if (ref.backend == backend->name()) {
          group.push_back(ref);
        }
      }
      if (group.empty()) {
        continue;
      }
      const auto part = backend->wait(group, timeout_sec * 1000);
      events.insert(events.end(), part.begin(), part.end());
    }

    if (events.empty()) {
      return "WAIT TIMEOUT after " + std::to_string(timeout_sec) +
             "s; no completion event arrived.";
    }
    std::ostringstream out;
    for (std::size_t index = 0; index < events.size(); ++index) {
      if (index > 0) {
        out << "\n";
      }
      out << format_event(events[index]);
    }
    return out.str();
  }

  if (name == "status") {
    std::string id = json_string(arguments, "id");
    const std::string requested = json_string(arguments, "backend");
    std::vector<WorkRef> refs;
    if (id.empty()) {
      refs = dispatched_refs_;
    } else {
      for (const auto& ref : dispatched_refs_) {
        if (ref.id == id) {
          refs.push_back(ref);
        }
      }
      if (refs.empty() && !requested.empty()) {
        refs.push_back(WorkRef{requested, id});
      }
    }
    if (!requested.empty()) {
      refs.erase(std::remove_if(refs.begin(), refs.end(),
                                [&](const WorkRef& ref) {
                                  return ref.backend != requested;
                                }),
                 refs.end());
    }
    if (refs.empty()) {
      return "No matching dispatched work.";
    }
    std::ostringstream out;
    for (std::size_t index = 0; index < refs.size(); ++index) {
      const WorkRef& ref = refs[index];
      IWorkBackend* backend = select_backend(ref.backend, nullptr);
      if (backend == nullptr) {
        continue;
      }
      const WorkStatus status = backend->status(ref);
      if (index > 0) {
        out << "\n";
      }
      out << "[" << ref.backend << "] " << ref.id
          << " state=" << status.state;
      if (!status.report_status.empty()) {
        out << " report=" << status.report_status;
      }
      if (!status.summary.empty()) {
        out << ": " << status.summary;
      }
    }
    return out.str();
  }

  return "ERROR (unknown_tool): " + name;
}

std::string SupervisorLoop::render_brief() const {
  BriefInput input;
  input.timestamp = task::now_iso8601();
  input.data_dir = options_.data_dir.string();
  if (deps_.runtime != nullptr) {
    input.isolation_level = deps_.runtime->isolation_level();
    for (const auto& item : deps_.runtime->list_tasks()) {
      BriefTask brief_task;
      brief_task.id = item.id;
      brief_task.title = item.title;
      brief_task.status = std::string(task::to_string(item.status));
      brief_task.total = 1;
      brief_task.done = item.status == task::TaskStatus::Done ? 1 : 0;
      brief_task.running = item.status == task::TaskStatus::Running ? 1 : 0;
      brief_task.blocked =
          (item.status == task::TaskStatus::Blocked ||
           item.status == task::TaskStatus::Failed ||
           item.status == task::TaskStatus::WaitingDecision)
              ? 1
              : 0;
      input.tasks.push_back(std::move(brief_task));
    }
    for (const auto& job : deps_.runtime->jobs()) {
      input.usage.worker_tokens += job.usage.total_tokens();
      if (!job_active(job)) {
        continue;
      }
      BriefWorker worker;
      worker.job_id = job.id;
      worker.worker = "worker";
      worker.elapsed = elapsed_label(job.started_ms);
      worker.last_activity =
          !job.summary.empty() ? job.summary
                              : (!job.error.empty() ? job.error : "running");
      input.running.push_back(std::move(worker));
    }
    for (const auto& escalation : deps_.runtime->escalations()) {
      if (escalation.answered || escalation.status != "open") {
        continue;
      }
      BriefAttention attention;
      attention.kind = "ESCALATE";
      attention.id = escalation.id;
      attention.task_id = escalation.task_id;
      attention.detail = escalation.question;
      if (!escalation.expect.empty()) {
        attention.expect = "[" + join(escalation.expect, "|") + "]";
      }
      input.attention.push_back(std::move(attention));
    }
    for (const auto& card : deps_.runtime->triage_cards()) {
      BriefAttention attention;
      attention.kind = "TRIAGE";
      attention.id = card.id;
      attention.task_id = card.task_id;
      attention.detail = card.failure_class + ": " + card.detail;
      if (!card.recommendations.empty()) {
        attention.suggested = join(card.recommendations, " / ");
      }
      input.attention.push_back(std::move(attention));
    }
  }
  if (hancho_ != nullptr && hancho_->enabled()) {
    input.hancho = hancho_->brief();
  }
  for (const auto& approval : approvals_.pending()) {
    BriefAttention attention;
    attention.kind = "APPROVAL";
    attention.id = approval.id;
    attention.detail = approval.tool + " awaits approval: " + approval.reason;
    input.attention.push_back(std::move(attention));
  }

  input.usage.supervisor_tokens = usage_.total_tokens();
  const long long cacheable =
      usage_.input_tokens + usage_.cache_read_input_tokens;
  if (cacheable > 0) {
    input.usage.cache_hit_ratio = static_cast<double>(
        usage_.cache_read_input_tokens) / static_cast<double>(cacheable);
  }

  if (deps_.sessions != nullptr) {
    for (const auto& [id, info] : deps_.sessions->nodes()) {
      ++input.sessions.total;
      if (info.status == "active") {
        ++input.sessions.active;
      } else if (info.status == "idle" || info.status == "waiting") {
        ++input.sessions.waiting;
      }
      BriefSessionLine line;
      line.id = id;
      line.purpose = info.purpose;
      line.symbol = deps_.sessions->graph().status_symbol(id);
      line.status = deps_.sessions->graph().status_label(id);
      line.output_version = info.output_version;
      line.children = info.children;
      line.attention = info.attention;
      line.unread = info.unread;
      input.session_lines.push_back(std::move(line));
    }
  } else {
    input.sessions.active = 1;
    input.sessions.total = 1;
  }
  if (deps_.concurrency != nullptr) {
    input.sessions.waiting += static_cast<int>(
        deps_.concurrency->waiting_llm(options_.provider));
  }

  SessionSuggestionSignals signals;
  signals.open_tasks = deps_.runtime ? deps_.runtime->open_task_count() : 0;
  signals.active_sessions = input.sessions.active;
  signals.attention_items = static_cast<int>(input.attention.size());
  signals.investigation_tokens = usage_.total_tokens();
  if (deps_.sessions != nullptr) {
    signals.recent_compactions = deps_.sessions->compaction_events();
  }
  if (deps_.runtime != nullptr) {
    signals.unrelated_task_groups =
        distinct_task_groups(deps_.runtime->list_tasks());
  }
  input.suggestions = detect_session_suggestions(signals);

  return render_supervisor_brief(input, limits_.brief_max_tokens);
}

std::string SupervisorLoop::format_event(const SupervisorEvent& event) const {
  std::ostringstream out;
  out << "[EVENT " << event_kind_name(event.kind) << "]";
  if (!event.id.empty()) {
    out << " " << event.id;
  }
  if (!event.task_id.empty()) {
    out << " task=" << event.task_id;
  }
  if (!event.job_id.empty()) {
    out << " job=" << event.job_id;
  }
  if (!event.detail.empty()) {
    out << ": " << event.detail;
  }
  switch (event.kind) {
    case SupervisorEventKind::JobFailed:
      out << "\nHint: inspect the triage card, then retry with task_manage or "
             "re-plan with dispatch.";
      break;
    case SupervisorEventKind::EscalationArrived:
      out << "\nHint: answer with resolve (include a rationale).";
      break;
    case SupervisorEventKind::TriageArrived:
      out << "\nHint: classify the failure and choose retry, re-dispatch or "
             "escalate.";
      break;
    default:
      break;
  }
  return out.str();
}

std::string SupervisorLoop::action_signature(
    const SupervisorAction& action) const {
  std::ostringstream out;
  out << action_kind_name(action.kind) << ":" << action.tool_name << ":";
  if (action.kind == ActionKind::Final) {
    out << truncate_bytes(action.text, 200);
  } else {
    out << action.arguments.dump();
  }
  return out.str();
}

std::string SupervisorLoop::execute_tool(const std::string& name,
                                          nlohmann::json arguments) {
  if (deps_.tools == nullptr) {
    return "ERROR (tool_unavailable): no tools are registered";
  }
  if (options_.harness.has_value() &&
      (name == "write" || name == "edit") &&
      (options_.harness->permissions.write == harness::WritePermission::None ||
       options_.harness->permissions.write_scope_empty)) {
    return "ERROR (policy_denied): the supervisor harness does not allow "
           "file writes";
  }

  PolicyContext context;
  context.current_session_id = options_.current_session_id;
  if (deps_.sessions != nullptr) {
    SessionManager* sessions = deps_.sessions;
    context.is_descendant = [sessions](const std::string& ancestor,
                                       const std::string& node) {
      return sessions->is_descendant(ancestor, node);
    };
  }
  const PolicyEvaluation policy = policy_.evaluate(name, arguments, context);
  if (policy.decision == PolicyDecision::Deny) {
    return "ERROR (policy_denied): " + policy.reason +
           "\nnext_actions: use dispatch instead";
  }

  bool approved = false;
  if (policy.decision == PolicyDecision::Confirm) {
    ApprovalRequest request;
    request.id = "appr_" + std::to_string(++approval_counter_);
    request.tool = name;
    request.arguments = arguments;
    request.reason = policy.reason;
    request.session_id = options_.current_session_id;

    ApprovalOutcome outcome = approvals_.request(request);
    if (outcome == ApprovalOutcome::Pending) {
      SupervisorEvent event;
      event.kind = SupervisorEventKind::ApprovalRequested;
      event.id = request.id;
      event.detail = name + ": " + policy.reason;
      event.data = {{"approvalId", request.id}, {"tool", name}};
      emitted_.push_back(event);
      outcome = await_approval(request);
    }
    if (outcome == ApprovalOutcome::Denied ||
        outcome == ApprovalOutcome::Pending) {
      return "ERROR (approval_denied): the user did not approve " + name +
             "\nnext_actions: try a non-destructive alternative or ask the "
             "user";
    }
    approved = true;
  }

  if (name == "exec") {
    const std::string command = json_string(arguments, "command");
    int requested_timeout = 0;
    if (arguments.is_object() && arguments.contains("timeout_ms") &&
        arguments.at("timeout_ms").is_number()) {
      requested_timeout = arguments.at("timeout_ms").get<int>();
    }
    const ExecVerdict verdict = guard_.inspect_exec(command, requested_timeout);
    if (!verdict.allowed) {
      std::string text = "ERROR (" + verdict.error_class + "): " + verdict.reason;
      if (!verdict.next_actions.empty()) {
        text += "\nnext_actions: " + join(verdict.next_actions, ", ");
      }
      return text;
    }
    arguments["timeout_ms"] = verdict.effective_timeout_ms;
    guard_.record_investigation();
  } else if (name == "read") {
    guard_.record_investigation();
  } else {
    guard_.record_productive();
  }

  if (name == "session_manage" && approved) {
    arguments["approved"] = true;
  }

  if (hancho_ != nullptr && hancho_->enabled() &&
      !options_.harness.has_value() &&
      (name == "taskqueue_wait" || name == "bt_wait" ||
       name == "hancho_query")) {
    try {
      return truncate_bytes(execute_hancho_tool(name, arguments), 4000);
    } catch (const std::exception& exception) {
      return "ERROR (hancho_error): " + std::string(exception.what()) +
             "\nnext_actions: check the arguments, then retry";
    }
  }

  if (name == "wait" || name == "status") {
    if (deps_.work_backends.empty()) {
      return "ERROR (tool_unavailable): no work backend is configured";
    }
    return execute_work_tool(name, arguments);
  }
  if (name == "dispatch" && !deps_.work_backends.empty()) {
    return execute_work_tool(name, arguments);
  }

  // One Design-role turn for plan / port proposals (design §6.0).  The design
  // response never enters the supervisor's message history; only the tool
  // result does.
  if (name == "session_manage" && deps_.design_llm != nullptr &&
      arguments.is_object()) {
    const std::string session_action = json_string(arguments, "action");
    const bool needs_plan =
        session_action == "plan" && !arguments.contains("sessions");
    const bool needs_ports =
        session_action == "ports" && !arguments.contains("ports");
    if (needs_plan || needs_ports) {
      SupervisorPrompt design_prompt;
      design_prompt.system =
          "You are the Kantoku Design LLM. You design Session graphs and "
          "structured output. Return ONLY one JSON object, no prose and no "
          "markdown.\n"
          "For a plan: {\"goal\": string, \"sessions\": [{\"purpose\": string, "
          "\"scope\": [string], \"ports\"?: {\"in\": [port], \"out\": [port]}}], "
          "\"edges\": [{\"from\": \"s0.out.summary\", \"to\": "
          "\"s1.in.instructions\", \"when\": \"every_publish\"}]}\n"
          "A port is {\"name\": string, \"kind\": "
          "\"text|summary|decisions|artifact|json\", \"required\"?: bool, "
          "\"accept\"?: \"one|many\", \"glob\"?: string, \"schema\"?: object, "
          "\"description\"?: string}.\n"
          "Purposes must be non-empty and unique, scopes unique, edges must "
          "reference s<index> and must not cycle.\n"
          "For ports: return {\"ports\": {\"in\": [port], \"out\": [port]}}.";
      std::ostringstream design_user;
      design_user << "Overall goal: " << options_.goal << "\n";
      for (const char* key : {"projectId", "sessionId", "goal"}) {
        if (arguments.contains(key)) {
          design_user << key << ": " << arguments.at(key).dump() << "\n";
        }
      }
      design_user << "\n" << render_brief();
      design_prompt.messages.push_back({"user", design_user.str(), {}, {}});
      design_prompt.model = options_.model;

      std::uint64_t ticket = 0;
      if (deps_.concurrency != nullptr) {
        ticket = deps_.concurrency->acquire_llm(options_.provider);
        while (!deps_.concurrency->llm_limiter().admitted(ticket)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      }
      SupervisorResponse design_response = deps_.design_llm->respond(design_prompt);
      if (deps_.concurrency != nullptr) {
        deps_.concurrency->release_llm(ticket);
      }
      ++design_calls_;
      add_usage(usage_, design_response.usage);
      if (!design_response.error.empty()) {
        return "ERROR (design_llm_failed): " + design_response.error +
               "\nnext_actions: retry, or provide the plan yourself";
      }
      const auto parsed = extract_json_object(design_response.text);
      if (!parsed.has_value()) {
        return "ERROR (design_llm_invalid_json): the Design LLM did not return "
               "a JSON object\nnext_actions: retry, or provide the plan "
               "yourself";
      }
      nlohmann::json designed = *parsed;
      if (designed.is_object() && designed.contains("plan") &&
          designed.at("plan").is_object()) {
        designed = designed.at("plan");
      }
      if (needs_plan) {
        if (designed.contains("sessions")) {
          arguments["sessions"] = designed.at("sessions");
        }
        if (designed.contains("edges")) {
          arguments["edges"] = designed.at("edges");
        }
        if (designed.contains("goal") && !arguments.contains("goal")) {
          arguments["goal"] = designed.at("goal");
        }
        if (!arguments.contains("sessions")) {
          return "ERROR (design_llm_invalid_plan): the Design LLM response has "
                 "no sessions\nnext_actions: retry, or provide the plan "
                 "yourself";
        }
      } else if (designed.contains("ports")) {
        arguments["ports"] = designed.at("ports");
      } else {
        arguments["ports"] = designed;
      }
    }
  }

  tools::ToolContext tool_context;
  tool_context.workspace = options_.workspace;
  tool_context.data_dir = options_.data_dir;
  tool_context.session_id = options_.current_session_id;
  if (options_.harness.has_value()) {
    tool_context.allowed_read_dirs = options_.harness->permissions.read_dirs;
    tool_context.allowed_write_dirs = options_.harness->permissions.write_dirs;
    tool_context.denied_dirs = options_.harness->permissions.denied_dirs;
    if (!options_.harness->permissions.allow_outside_path) {
      tool_context.approve_outside_path =
          [](const std::string&, const std::filesystem::path&,
             const std::string&) { return false; };
    }
  }
  platform::append_private_dir_deny(&tool_context.denied_dirs);
  const tools::ToolResult result =
      deps_.tools->invoke(name, arguments, tool_context);
  std::string observation =
      result.ok ? result.content : result.render_error();
  if (!result.ok && result.error_class == "session_depth_exceeded" &&
      deps_.runtime != nullptr) {
    deps_.runtime->create_escalation(
        "", "Session parent depth limit exceeded", result.error,
        {"merge sessions", "reuse an existing session", "stop"}, nullptr);
    observation += "\n[HARNESS] escalated to the user: session depth limit.";
  }
  if (name == "exec" && guard_.over_investigation_limit()) {
    observation +=
        "\n[HARNESS] consecutive read/exec limit reached; dispatch the next "
        "step to a worker or escalate.";
  }
  return truncate_bytes(observation, 4000);
}

std::vector<llm::LlmTool> SupervisorLoop::hancho_tool_definitions() const {
  std::vector<llm::LlmTool> result;
  if (hancho_ == nullptr || !hancho_->enabled()) {
    return result;
  }

  llm::LlmTool taskqueue_wait;
  taskqueue_wait.name = "taskqueue_wait";
  taskqueue_wait.description =
      "Wait for Hancho taskqueue jobs to finish. The harness sleeps until the "
      "job succeeds, fails or needs a decision; do not poll.";
  taskqueue_wait.parameters = {
      {"type", "object"},
      {"properties",
       {{"jobIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"id", {{"type", "string"}}},
        {"queue", {{"type", "string"}}},
        {"timeoutSec", {{"type", "integer"}, {"minimum", 0}}}}},
      {"additionalProperties", false}};
  result.push_back(std::move(taskqueue_wait));

  llm::LlmTool bt_wait;
  bt_wait.name = "bt_wait";
  bt_wait.description =
      "Wait for Hancho behavior trees to finish or escalate. Returns when the "
      "tree completes, fails or needs a supervisor decision.";
  bt_wait.parameters = {
      {"type", "object"},
      {"properties",
       {{"btIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"id", {{"type", "string"}}},
        {"timeoutSec", {{"type", "integer"}, {"minimum", 0}}}}},
      {"additionalProperties", false}};
  result.push_back(std::move(bt_wait));

  llm::LlmTool query;
  query.name = "hancho_query";
  query.description =
      "Inspect the Hancho backend (read-only): status, task, taskqueue, bt, "
      "triage, usage or memory. Use it instead of guessing from raw logs.";
  query.parameters = {
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", nlohmann::json::array({"status", "task", "taskqueue", "bt",
                                          "triage", "usage", "memory"})}}},
        {"id", {{"type", "string"}}},
        {"query", {{"type", "string"}}},
        {"limit", {{"type", "integer"}, {"minimum", 1}}}}},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false}};
  result.push_back(std::move(query));
  return result;
}

std::string SupervisorLoop::execute_hancho_tool(
    const std::string& name, const nlohmann::json& arguments) {
  if (hancho_ == nullptr) {
    return "ERROR (hancho_unavailable): the Hancho bridge is not enabled\n"
           "next_actions: run in a workspace with .hancho, or set "
           "hancho.mode=on";
  }
  int timeout_sec = hancho_->settings().default_wait_sec;
  if (arguments.is_object() && arguments.contains("timeoutSec") &&
      arguments.at("timeoutSec").is_number()) {
    const auto& value = arguments.at("timeoutSec");
    timeout_sec = value.is_number_integer()
                      ? value.get<int>()
                      : static_cast<int>(value.get<double>());
  }
  timeout_sec = std::max(0, std::min(timeout_sec,
                                    hancho_->settings().max_wait_sec));

  if (name == "taskqueue_wait" || name == "bt_wait") {
    std::vector<std::string> ids;
    const char* array_key = name == "taskqueue_wait" ? "jobIds" : "btIds";
    if (arguments.is_object() && arguments.contains(array_key) &&
        arguments.at(array_key).is_array()) {
      for (const auto& item : arguments.at(array_key)) {
        if (item.is_string()) {
          ids.push_back(item.get<std::string>());
        }
      }
    }
    if (ids.empty() && arguments.is_object() && arguments.contains("id") &&
        arguments.at("id").is_string()) {
      ids.push_back(arguments.at("id").get<std::string>());
    }
    if (name == "taskqueue_wait" && ids.empty() && arguments.is_object() &&
        arguments.contains("queue") && arguments.at("queue").is_string()) {
      const hancho::HanchoWaitOutcome outcome = hancho_->wait_for_queue(
          arguments.at("queue").get<std::string>(), timeout_sec * 1000);
      return outcome.render();
    }
    const hancho::HanchoWaitOutcome outcome =
        name == "taskqueue_wait"
            ? hancho_->wait_for_jobs(ids, timeout_sec * 1000)
            : hancho_->wait_for_bt(ids, timeout_sec * 1000);
    return outcome.render();
  }

  std::string action = "status";
  std::string id;
  std::string text;
  int limit = 0;
  if (arguments.is_object()) {
    if (arguments.contains("action") && arguments.at("action").is_string()) {
      action = arguments.at("action").get<std::string>();
    }
    if (arguments.contains("id") && arguments.at("id").is_string()) {
      id = arguments.at("id").get<std::string>();
    }
    if (arguments.contains("query") && arguments.at("query").is_string()) {
      text = arguments.at("query").get<std::string>();
    }
    if (arguments.contains("limit") && arguments.at("limit").is_number()) {
      limit = arguments.at("limit").get<int>();
    }
  }
  const nlohmann::json result = hancho_->query(action, id, text, limit);
  if (result.contains("ok") && result.at("ok").is_boolean() &&
      !result.at("ok").get<bool>()) {
    const hancho::HanchoError error = hancho::normalize_hancho_error(result);
    std::ostringstream out;
    out << "ERROR (" << error.error_class << "): " << error.summary;
    if (!error.next_actions.empty()) {
      out << "\nnext_actions: " << join(error.next_actions, ", ");
    }
    return out.str();
  }
  return result.dump(2);
}

void SupervisorLoop::sync_hancho_tasks() {
  if (hancho_ == nullptr || deps_.runtime == nullptr ||
      !hancho_->settings().mirror_tasks) {
    return;
  }
  const std::vector<task::Task> mirrored = hancho_->project_tasks();
  if (mirrored.empty()) {
    return;
  }
  std::string error;
  deps_.runtime->merge_tasks(mirrored, &error);
}

ApprovalOutcome SupervisorLoop::await_approval(const ApprovalRequest& request) {
  if (deps_.events == nullptr) {
    return ApprovalOutcome::Pending;
  }
  while (true) {
    const auto event = deps_.events->wait_for_event(limits_.idle_wait_timeout_ms);
    ++waits_;
    if (!event.has_value()) {
      return ApprovalOutcome::Pending;
    }
    if (event->kind == SupervisorEventKind::ApprovalDecided) {
      std::string id = event->id;
      if (event->data.is_object() && event->data.contains("approvalId") &&
          event->data.at("approvalId").is_string()) {
        id = event->data.at("approvalId").get<std::string>();
      }
      if (id == request.id) {
        std::string outcome_text = json_string(event->data, "outcome");
        if (outcome_text.empty()) {
          outcome_text = event->detail;
        }
        outcome_text = lowercase(outcome_text);
        const ApprovalOutcome outcome =
            outcome_text.find("approv") != std::string::npos
                ? ApprovalOutcome::Approved
                : ApprovalOutcome::Denied;
        approvals_.decide(request.id, outcome);
        emitted_.push_back(*event);
        return outcome;
      }
    }
    pending_events_.push_back(*event);
  }
}

void SupervisorLoop::drain_pending_events(std::string* observations) {
  auto append = [&](const SupervisorEvent& event) {
    if (observations == nullptr) {
      return;
    }
    if (!observations->empty()) {
      observations->push_back('\n');
    }
    *observations += format_event(event);
  };

  std::deque<SupervisorEvent> queued;
  queued.swap(pending_events_);
  for (const auto& event : queued) {
    append(event);
  }
  if (deps_.events != nullptr) {
    while (deps_.events->has_pending_events()) {
      const auto event = deps_.events->wait_for_event(0);
      if (!event.has_value()) {
        break;
      }
      append(*event);
    }
  }
  if (hancho_ != nullptr && hancho_->enabled()) {
    for (const auto& event : hancho_->poll_events()) {
      append(event);
    }
  }
}

void SupervisorLoop::drain_steering() {
  while (!steering_.empty()) {
    messages_.push_back({"user", "[STEERING] " + steering_.front(), {}, {}});
    steering_.pop_front();
  }
  while (!followups_.empty()) {
    messages_.push_back({"user", "[FOLLOW-UP] " + followups_.front(), {}, {}});
    followups_.pop_front();
  }
}

bool SupervisorLoop::wait_for_work(std::string* observations) {
  const bool has_runtime = deps_.runtime != nullptr && deps_.events != nullptr;
  const bool has_hancho = hancho_ != nullptr && hancho_->enabled();
  if (!has_runtime && !has_hancho) {
    return true;
  }
  auto any_work = [&]() {
    return (has_runtime && deps_.runtime->has_running_jobs()) ||
           (has_hancho && hancho_->has_active_work());
  };
  while (any_work()) {
    std::optional<SupervisorEvent> event;
    if (has_hancho && hancho_->has_pending_events()) {
      event = hancho_->wait_for_event(0);
    }
    const int slice_ms =
        has_hancho
            ? std::min(limits_.idle_wait_timeout_ms,
                       std::max(10, hancho_->poll_interval_ms()))
            : limits_.idle_wait_timeout_ms;
    if (!event.has_value() && has_runtime &&
        deps_.runtime->has_running_jobs()) {
      event = deps_.events->wait_for_event(slice_ms);
      ++waits_;
    }
    if (!event.has_value() && has_hancho) {
      event = hancho_->wait_for_event(slice_ms);
      ++waits_;
    }
    if (!event.has_value()) {
      // A live Hancho job may run for a long time without emitting an event;
      // Hancho owns its timeout, so do not treat that as supervisor idleness.
      if (has_hancho && hancho_->has_active_work()) {
        continue;
      }
      ++idle_timeouts_;
      if (idle_timeouts_ > limits_.max_idle_timeouts) {
        return false;
      }
      continue;
    }
    idle_timeouts_ = 0;
    if (observations != nullptr) {
      if (!observations->empty()) {
        observations->push_back('\n');
      }
      *observations += format_event(*event);
    }
    drain_pending_events(observations);
    return true;
  }
  return true;
}

SupervisorLoopResult SupervisorLoop::finish(SupervisorStopReason reason,
                                            std::string error,
                                            std::string final_text) {
  SupervisorLoopResult result;
  result.reason = reason;
  result.error = std::move(error);
  result.final_text = std::move(final_text);
  result.turns = turns_;
  result.llm_calls = llm_calls_;
  result.design_calls = design_calls_;
  result.waits = waits_;
  result.reprompts = reprompts_;
  result.usage = usage_;
  result.events = emitted_;
  return result;
}

SupervisorLoopResult SupervisorLoop::run() {
  if (deps_.llm == nullptr) {
    return finish(SupervisorStopReason::Error, "no supervisor LLM configured");
  }
  messages_.push_back({"user", options_.goal, {}, {}});

  while (true) {
    sync_hancho_tasks();
    drain_steering();
    if (options_.harness.has_value()) {
      const int max_turns = options_.harness->loop.max_turns;
      if (max_turns > 0 && turns_ >= max_turns) {
        return finish(SupervisorStopReason::MaxTurns, "max turns reached");
      }
    } else if (turns_ >= limits_.max_turns) {
      return finish(SupervisorStopReason::MaxTurns, "max turns reached");
    }
    if (limits_.max_budget_tokens > 0 &&
        usage_.total_tokens() >= limits_.max_budget_tokens) {
      return finish(SupervisorStopReason::BudgetExceeded,
                    "token budget exhausted");
    }

    std::string pre_observations;
    drain_pending_events(&pre_observations);
    if (!pre_observations.empty()) {
      messages_.push_back({"user", pre_observations, {}, {}});
    }

    SupervisorPrompt prompt;
    prompt.system = build_system_prompt();
    prompt.model = options_.model;
    if (options_.harness.has_value()) {
      prompt.tools = harness_tool_definitions();
    } else {
      if (deps_.tools != nullptr) {
        prompt.tools = deps_.tools->definitions();
      }
      for (auto& definition : hancho_tool_definitions()) {
        const bool exists =
            std::any_of(prompt.tools.begin(), prompt.tools.end(),
                        [&](const llm::LlmTool& tool) {
                          return tool.name == definition.name;
                        });
        if (!exists) {
          prompt.tools.push_back(std::move(definition));
        }
      }
    }
    prompt.messages = messages_;
    prompt.messages.push_back(
        {"user", "[EPHEMERAL BRIEF]\n" + render_brief(), {}, {}});

    std::uint64_t request_ticket = 0;
    if (deps_.concurrency != nullptr) {
      request_ticket = deps_.concurrency->acquire_llm(options_.provider);
      while (!deps_.concurrency->llm_limiter().admitted(request_ticket)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    SupervisorResponse response = deps_.llm->respond(prompt);
    if (deps_.concurrency != nullptr) {
      deps_.concurrency->release_llm(request_ticket);
    }
    ++turns_;
    ++llm_calls_;
    add_usage(usage_, response.usage);

    if (!response.error.empty()) {
      ++consecutive_violations_;
      if (consecutive_violations_ > limits_.max_reprompts) {
        return finish(SupervisorStopReason::Escalated,
                      "LLM request failed: " + response.error);
      }
      ++reprompts_;
      messages_.push_back(
          {"user",
           "[HARNESS] The LLM request failed: " + response.error +
               "\nRetry with exactly one valid action.",
           {},
           {}});
      continue;
    }

    ProtocolSchema protocol = protocol_schema();
    const ProtocolParseResult parsed =
        parse_supervisor_response(response, protocol);
    std::string structured_call_id;
    if (parsed.ok && response.tool_calls.size() == 1) {
      const auto& call = response.tool_calls.front();
      structured_call_id = call.id.empty()
                               ? "supervisor_call_" + std::to_string(turns_)
                               : call.id;
      llm::LlmMessage assistant;
      assistant.role = "assistant";
      assistant.content = response.text;
      if (!response.text.empty()) {
        llm::ContentBlock text_block;
        text_block.type = llm::ContentBlockType::Text;
        text_block.text = response.text;
        assistant.blocks.push_back(std::move(text_block));
      }
      llm::ContentBlock call_block;
      call_block.type = llm::ContentBlockType::ToolUse;
      call_block.id = structured_call_id;
      call_block.name = call.name;
      call_block.input = parsed.action.arguments;
      assistant.blocks.push_back(std::move(call_block));
      messages_.push_back(std::move(assistant));
    } else {
      std::string assistant_text = response.text;
      if (!response.tool_calls.empty()) {
        if (!assistant_text.empty()) {
          assistant_text.push_back('\n');
        }
        assistant_text += "[tool call] ";
        for (std::size_t i = 0; i < response.tool_calls.size(); ++i) {
          if (i > 0) {
            assistant_text += ", ";
          }
          assistant_text += response.tool_calls[i].name + "(" +
                            response.tool_calls[i].arguments + ")";
        }
      }
      if (!assistant_text.empty()) {
        messages_.push_back({"assistant", assistant_text, {}, {}});
      }
    }
    if (!parsed.ok) {
      ++consecutive_violations_;
      if (consecutive_violations_ > limits_.max_reprompts) {
        if (deps_.runtime != nullptr) {
          deps_.runtime->create_escalation(
              "", "Supervisor response could not be parsed",
              parsed.violation.detail, {"retry", "stop"}, nullptr);
        }
        return finish(SupervisorStopReason::Escalated,
                      "protocol violation: " + parsed.violation.detail);
      }
      ++reprompts_;
      std::string correction =
          correction_prompt(parsed.violation, consecutive_violations_);
      if (hancho_ != nullptr && hancho_->enabled()) {
        correction +=
            "Hancho tools are also available: taskqueue_wait, bt_wait, "
            "hancho_query.\n";
      }
      messages_.push_back({"user", correction, {}, {}});
      continue;
    }
    consecutive_violations_ = 0;

    const SupervisorAction& action = parsed.action;
    const std::string signature = action_signature(action);
    const bool blocking_wait =
        action.tool_name == "taskqueue_wait" || action.tool_name == "bt_wait" ||
        action.tool_name == "wait";
    if (blocking_wait) {
      last_signature_.clear();
      same_action_count_ = 0;
    } else if (signature == last_signature_) {
      ++same_action_count_;
    } else {
      last_signature_ = signature;
      same_action_count_ = 1;
    }
    const int max_same_action =
        options_.harness.has_value()
            ? options_.harness->loop.max_consecutive_same_action
            : limits_.max_consecutive_same_action;
    if (max_same_action > 0 && same_action_count_ >= max_same_action) {
      return finish(SupervisorStopReason::RepeatedAction,
                    "the same action was repeated " +
                        std::to_string(same_action_count_) + " times");
    }

    if (action.kind == ActionKind::Final) {
      return finish(SupervisorStopReason::Final, {}, action.text);
    }

    std::string observation;
    if (action.kind == ActionKind::Dispatch) {
      observation = execute_tool("dispatch", action.arguments);
    } else {
      observation = execute_tool(action.tool_name, action.arguments);
    }
    if (!structured_call_id.empty()) {
      llm::LlmMessage tool_message;
      tool_message.role = "tool";
      tool_message.name = action.tool_name;
      tool_message.tool_call_id = structured_call_id;
      tool_message.content = observation;
      llm::ContentBlock result_block;
      result_block.type = llm::ContentBlockType::ToolResult;
      result_block.tool_use_id = structured_call_id;
      result_block.text = observation;
      result_block.is_error = observation.rfind("ERROR (", 0) == 0;
      tool_message.blocks.push_back(std::move(result_block));
      messages_.push_back(std::move(tool_message));
    } else if (!observation.empty()) {
      messages_.push_back({"user", observation, {}, {}});
    }

    std::string waited;
    if (!wait_for_work(&waited)) {
      return finish(SupervisorStopReason::IdleTimeout,
                    "no worker events arrived within the idle timeout");
    }
    if (!waited.empty()) {
      messages_.push_back({"user", waited, {}, {}});
    }

    if (!final_prompt_sent_ && deps_.runtime != nullptr &&
        !deps_.runtime->list_tasks().empty() &&
        deps_.runtime->all_tasks_terminal() &&
        !deps_.runtime->has_running_jobs()) {
      messages_.push_back(
          {"user",
           "[HARNESS] All monitored tasks are terminal. Return the final "
           "summary now (text only, no tool call).",
           {},
           {}});
      final_prompt_sent_ = true;
    }
  }
}

}  // namespace kantoku::supervisor
