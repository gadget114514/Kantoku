#include "core/supervisor/policy.h"

#include <algorithm>

#include "core/supervisor/types.h"

namespace kantoku::supervisor {
namespace {

std::string json_action(const nlohmann::json& arguments) {
  if (!arguments.is_object()) {
    return {};
  }
  const auto it = arguments.find("action");
  if (it == arguments.end() || !it->is_string()) {
    return {};
  }
  return it->get<std::string>();
}

}  // namespace

std::string_view policy_decision_name(PolicyDecision decision) {
  switch (decision) {
    case PolicyDecision::Allow:
      return "allow";
    case PolicyDecision::Confirm:
      return "confirm";
    case PolicyDecision::Deny:
      return "deny";
  }
  return "confirm";
}

std::optional<PolicyDecision> parse_policy_decision(std::string_view name) {
  const std::string lowered = lowercase(std::string(name));
  if (lowered == "allow") {
    return PolicyDecision::Allow;
  }
  if (lowered == "confirm" || lowered == "ask") {
    return PolicyDecision::Confirm;
  }
  if (lowered == "deny" || lowered == "block") {
    return PolicyDecision::Deny;
  }
  return std::nullopt;
}

PolicyEngine::PolicyEngine() {
  // Defaults from design §3.3.
  set("read", PolicyDecision::Allow, "read-only inspection");
  set("exec", PolicyDecision::Allow,
      "read-only investigation; the boundary guard limits duration and commands");
  set("task_manage", PolicyDecision::Allow, "task bookkeeping");
  set_action("task_manage", "cancel", PolicyDecision::Confirm,
             "cancelling a task stops its worker");
  set("dispatch", PolicyDecision::Allow, "worker delegation");
  set("resolve", PolicyDecision::Allow, "answering an escalation");
  set("memory_query", PolicyDecision::Allow, "read-only memory lookup");
  set("taskqueue_wait", PolicyDecision::Allow,
      "waiting on Hancho jobs is blocking, not polling");
  set("bt_wait", PolicyDecision::Allow,
      "waiting on a Hancho behavior tree is blocking, not polling");
  set("hancho_query", PolicyDecision::Allow,
      "read-only Hancho backend inspection");
  set("session_manage", PolicyDecision::Allow, "session bookkeeping");
  set_action("session_manage", "archive", PolicyDecision::Confirm,
             "archiving a session hides it from the active set");
  set_action("session_manage", "delete", PolicyDecision::Confirm,
             "deleting a session is destructive");

  set("kill_process", PolicyDecision::Confirm, "terminating a process");
  set("power_suspend", PolicyDecision::Confirm, "suspending the machine");
  set("write", PolicyDecision::Deny,
      "the supervisor has no file editing tools");
  set("edit", PolicyDecision::Deny,
      "the supervisor has no file editing tools");
  set("patch", PolicyDecision::Deny,
      "the supervisor has no file editing tools");
}

void PolicyEngine::set_default(PolicyDecision decision) {
  default_decision_ = decision;
}

void PolicyEngine::set(std::string tool, PolicyDecision decision,
                       std::string reason) {
  tools_[std::move(tool)] = {decision, std::move(reason)};
}

void PolicyEngine::set_action(std::string tool, std::string action,
                              PolicyDecision decision, std::string reason) {
  actions_[std::move(tool)][std::move(action)] = {decision, std::move(reason)};
}

PolicyEvaluation PolicyEngine::evaluate(std::string_view tool,
                                        const nlohmann::json& arguments,
                                        const PolicyContext& context) const {
  const std::string name(tool);
  const std::string action = json_action(arguments);

  if (!action.empty()) {
    const auto tool_it = actions_.find(name);
    if (tool_it != actions_.end()) {
      const auto action_it = tool_it->second.find(action);
      if (action_it != tool_it->second.end()) {
        return {action_it->second.first, action_it->second.second};
      }
    }
  }

  // session_manage move: allowed for own descendants, confirm otherwise.
  if (name == "session_manage" && action == "move") {
    std::string target;
    if (arguments.is_object() && arguments.contains("sessionId") &&
        arguments.at("sessionId").is_string()) {
      target = arguments.at("sessionId").get<std::string>();
    }
    const bool descendant =
        context.is_descendant && !target.empty() &&
        context.is_descendant(context.current_session_id, target);
    if (descendant) {
      return {PolicyDecision::Allow, "moving your own descendant session"};
    }
    return {PolicyDecision::Confirm,
            "moving a session outside your own subtree"};
  }

  // Port changes on another session need approval; your own session (or a
  // descendant) is yours to shape.
  if (name == "session_manage" && action == "ports") {
    std::string target;
    if (arguments.is_object() && arguments.contains("sessionId") &&
        arguments.at("sessionId").is_string()) {
      target = arguments.at("sessionId").get<std::string>();
    }
    const bool own = target.empty() ||
                     target == context.current_session_id ||
                     (context.is_descendant && !target.empty() &&
                      context.is_descendant(context.current_session_id,
                                            target));
    if (own) {
      return {PolicyDecision::Allow, "changing your own session ports"};
    }
    return {PolicyDecision::Confirm, "changing another session's ports"};
  }

  const auto it = tools_.find(name);
  if (it != tools_.end()) {
    return {it->second.first, it->second.second};
  }
  return {default_decision_,
          "unknown tool uses the default policy (confirm unless configured)"};
}

nlohmann::json PolicyEngine::to_json() const {
  nlohmann::json value = {{"default", policy_decision_name(default_decision_)}};
  nlohmann::json tools = nlohmann::json::object();
  for (const auto& [name, rule] : tools_) {
    tools[name] = {{"decision", policy_decision_name(rule.first)},
                   {"reason", rule.second}};
  }
  value["tools"] = std::move(tools);
  return value;
}

std::string_view approval_outcome_name(ApprovalOutcome outcome) {
  switch (outcome) {
    case ApprovalOutcome::Approved:
      return "approved";
    case ApprovalOutcome::Denied:
      return "denied";
    case ApprovalOutcome::Pending:
      return "pending";
  }
  return "pending";
}

ApprovalGate::ApprovalGate(ApprovalHandler handler)
    : handler_(std::move(handler)) {}

void ApprovalGate::set_handler(ApprovalHandler handler) {
  handler_ = std::move(handler);
}

ApprovalOutcome ApprovalGate::request(const ApprovalRequest& request) {
  ApprovalRequest stored = request;
  if (stored.id.empty()) {
    stored.id = "appr_" + std::to_string(next_id_++);
  }
  ApprovalOutcome outcome = ApprovalOutcome::Pending;
  if (handler_) {
    outcome = handler_(stored);
  }
  if (outcome == ApprovalOutcome::Pending) {
    pending_.push_back(stored);
  } else {
    decided_.push_back({stored, outcome});
  }
  return outcome;
}

bool ApprovalGate::decide(const std::string& id, ApprovalOutcome outcome) {
  if (outcome == ApprovalOutcome::Pending) {
    return false;
  }
  const auto it = std::find_if(pending_.begin(), pending_.end(),
                               [&](const ApprovalRequest& request) {
                                 return request.id == id;
                               });
  if (it == pending_.end()) {
    return false;
  }
  decided_.push_back({*it, outcome});
  pending_.erase(it);
  return true;
}

std::optional<ApprovalRequest> ApprovalGate::find_pending(
    const std::string& id) const {
  for (const auto& request : pending_) {
    if (request.id == id) {
      return request;
    }
  }
  return std::nullopt;
}

}  // namespace kantoku::supervisor
