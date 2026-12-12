#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/hancho/hancho_bridge.h"
#include "core/exec/process.h"
#include "core/harness/resolve.h"
#include "core/llm/provider.h"
#include "core/supervisor/action_protocol.h"
#include "core/supervisor/boundary_guard.h"
#include "core/supervisor/brief.h"
#include "core/supervisor/policy.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/session_manager.h"
#include "core/supervisor/work_backend.h"
#include "core/tools/tool_registry.h"

namespace kantoku::supervisor {

struct SupervisorLoopOptions {
  std::string goal;
  std::string system_prompt;
  std::string model;
  std::string provider = "default";
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  std::string current_session_id;
  // Hancho integration (design §9.3).  Auto enables the bridge when
  // <workspace>/.hancho exists; Off forces standalone mode.
  hancho::HanchoMode hancho_mode = hancho::HanchoMode::Auto;
  std::filesystem::path hancho_data_dir;
  // Resolved supervisor harness (harness-switching spec §4). When set, the
  // system prompt, tool set, permissions and loop limits come from it.
  std::optional<harness::ResolvedHarness> harness;
};

struct SupervisorLimits {
  int max_turns = 40;
  int max_reprompts = 1;
  int max_consecutive_same_action = 3;
  long long max_budget_tokens = 0;  // 0 means unlimited
  int idle_wait_timeout_ms = 60000;
  int max_idle_timeouts = 2;
  int max_consecutive_investigation = 4;
  int brief_max_tokens = kBriefMaxTokens;
};

enum class SupervisorStopReason {
  Final,
  MaxTurns,
  RepeatedAction,
  BudgetExceeded,
  Escalated,
  ProtocolFailure,
  IdleTimeout,
  Error,
};

std::string_view stop_reason_name(SupervisorStopReason reason);

struct SupervisorLoopResult {
  SupervisorStopReason reason = SupervisorStopReason::Error;
  std::string final_text;
  std::string error;
  int turns = 0;
  int llm_calls = 0;
  int design_calls = 0;
  int waits = 0;
  int reprompts = 0;
  llm::Usage usage;
  std::vector<SupervisorEvent> events;
};

struct SupervisorLoopDeps {
  ISupervisorLlm* llm = nullptr;
  ISupervisorRuntime* runtime = nullptr;
  IEventSource* events = nullptr;
  tools::ToolRegistry* tools = nullptr;
  SessionManager* sessions = nullptr;
  SupervisorConcurrency* concurrency = nullptr;
  // Optional Design role used for one turn when a plan or port proposal has to
  // be designed (design §6.0).  Its response is not added to the supervisor
  // history; only the validated result is.
  ISupervisorLlm* design_llm = nullptr;
  // Optional externally owned Hancho bridge (tests / GUI host).  When null the
  // loop detects .hancho itself and owns the bridge.
  hancho::HanchoBridge* hancho = nullptr;
  // Optional hancho-cli runner; when empty the loop resolves hancho-cli from
  // PATH (only used for live queries, with the data-dir as a fallback).
  hancho::HanchoCommandRunner hancho_runner = {};
  // Work backends for the abstracted dispatch/wait/status tools (§5.5).
  std::vector<IWorkBackend*> work_backends;
};

// Event-driven supervisor loop (design §3.1): one action per turn, sleeps
// while workers run (no LLM calls), wakes on job / escalation / triage /
// approval events, and stops when the supervisor reports a final summary or a
// loop limit is hit.
class SupervisorLoop {
 public:
  SupervisorLoop(SupervisorLoopDeps deps, SupervisorLoopOptions options,
                 SupervisorLimits limits = {});

  SupervisorLoopResult run();

  void steer(std::string text);
  void follow_up(std::string text);

  PolicyEngine& policy() { return policy_; }
  ApprovalGate& approvals() { return approvals_; }
  SupervisorBoundaryGuard& guard() { return guard_; }
  // Hancho bridge for a Resources pane (nullptr when standalone).  The loop
  // keeps ownership.
  hancho::HanchoBridge* hancho() { return hancho_; }
  const hancho::HanchoBridge* hancho() const { return hancho_; }
  const std::vector<SupervisorEvent>& emitted_events() const {
    return emitted_;
  }

 private:
  struct ActionOutcome {
    std::string observation;
    bool stop = false;
    SupervisorStopReason reason = SupervisorStopReason::Error;
    std::string error;
  };

  std::string build_system_prompt() const;
  std::string render_brief() const;
  std::string format_event(const SupervisorEvent& event) const;
  std::string action_signature(const SupervisorAction& action) const;

  ActionOutcome execute_action(const SupervisorAction& action);
  std::string execute_tool(const std::string& name,
                           nlohmann::json arguments);
  std::vector<llm::LlmTool> harness_tool_definitions() const;
  ProtocolSchema protocol_schema() const;
  IWorkBackend* select_backend(const std::string& requested,
                               std::string* error) const;
  std::string execute_work_tool(const std::string& name,
                                const nlohmann::json& arguments);
  std::vector<llm::LlmTool> hancho_tool_definitions() const;
  std::string execute_hancho_tool(const std::string& name,
                                  const nlohmann::json& arguments);
  void sync_hancho_tasks();
  ApprovalOutcome await_approval(const ApprovalRequest& request);
  bool wait_for_work(std::string* observations);
  void drain_pending_events(std::string* observations);
  void drain_steering();

  SupervisorLoopResult finish(SupervisorStopReason reason, std::string error,
                              std::string final_text = {});

  SupervisorLoopDeps deps_;
  SupervisorLoopOptions options_;
  SupervisorLimits limits_;

  std::unique_ptr<hancho::HanchoBridge> owned_hancho_;
  hancho::HanchoBridge* hancho_ = nullptr;
  std::unique_ptr<exec::IProcessRunner> hancho_process_runner_;

  PolicyEngine policy_;
  ApprovalGate approvals_;
  SupervisorBoundaryGuard guard_;

  std::vector<llm::LlmMessage> messages_;
  std::vector<SupervisorEvent> emitted_;
  std::deque<SupervisorEvent> pending_events_;
  std::deque<std::string> steering_;
  std::deque<std::string> followups_;

  llm::Usage usage_;
  int turns_ = 0;
  int llm_calls_ = 0;
  int waits_ = 0;
  int reprompts_ = 0;
  int design_calls_ = 0;
  int consecutive_violations_ = 0;
  int idle_timeouts_ = 0;

  std::string last_signature_;
  int same_action_count_ = 0;
  int approval_counter_ = 0;
  bool final_prompt_sent_ = false;
  std::vector<WorkRef> dispatched_refs_;
};

}  // namespace kantoku::supervisor
