#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::supervisor {

// Tool-level allow / confirm / deny policy (design §3.3).
enum class PolicyDecision { Allow, Confirm, Deny };

std::string_view policy_decision_name(PolicyDecision decision);
std::optional<PolicyDecision> parse_policy_decision(std::string_view name);

struct PolicyContext {
  std::string current_session_id;
  std::function<bool(const std::string& ancestor, const std::string& node)>
      is_descendant;
};

struct PolicyEvaluation {
  PolicyDecision decision = PolicyDecision::Allow;
  std::string reason;
};

class PolicyEngine {
 public:
  PolicyEngine();

  void set_default(PolicyDecision decision);
  void set(std::string tool, PolicyDecision decision, std::string reason = {});
  void set_action(std::string tool, std::string action,
                  PolicyDecision decision, std::string reason = {});

  PolicyEvaluation evaluate(std::string_view tool,
                            const nlohmann::json& arguments,
                            const PolicyContext& context = {}) const;

  nlohmann::json to_json() const;

 private:
  PolicyDecision default_decision_ = PolicyDecision::Confirm;
  std::map<std::string, std::pair<PolicyDecision, std::string>> tools_;
  std::map<std::string, std::map<std::string, std::pair<PolicyDecision, std::string>>>
      actions_;
};

// A destructive action waiting for a human decision.
struct ApprovalRequest {
  std::string id;
  std::string tool;
  nlohmann::json arguments = nlohmann::json::object();
  std::string reason;
  std::string session_id;
};

enum class ApprovalOutcome { Approved, Denied, Pending };

std::string_view approval_outcome_name(ApprovalOutcome outcome);

using ApprovalHandler = std::function<ApprovalOutcome(const ApprovalRequest&)>;

// Tracks pending approvals and their outcomes.  A handler models the GUI /
// CLI prompt; returning Pending means the loop must wait for an event.
class ApprovalGate {
 public:
  ApprovalGate() = default;
  explicit ApprovalGate(ApprovalHandler handler);

  void set_handler(ApprovalHandler handler);

  ApprovalOutcome request(const ApprovalRequest& request);
  bool decide(const std::string& id, ApprovalOutcome outcome);

  const std::vector<ApprovalRequest>& pending() const { return pending_; }
  const std::vector<std::pair<ApprovalRequest, ApprovalOutcome>>& decided()
      const {
    return decided_;
  }
  std::optional<ApprovalRequest> find_pending(const std::string& id) const;

 private:
  ApprovalHandler handler_;
  std::vector<ApprovalRequest> pending_;
  std::vector<std::pair<ApprovalRequest, ApprovalOutcome>> decided_;
  int next_id_ = 1;
};

}  // namespace kantoku::supervisor
