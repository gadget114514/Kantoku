#pragma once

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/agent/agent_config.h"
#include "core/agent/compactor.h"
#include "core/agent/context_assembler.h"
#include "core/llm/provider.h"
#include "core/session/session.h"
#include "core/tools/tool_registry.h"

namespace kantoku::agent {

struct AgentRunOptions {
  std::string system_prefix;
  std::string model_override;
  int max_turns = 0;
  std::string leaf;
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  std::function<std::string()> brief_provider;
  // Ephemeral context injected once, as the first message of the first LLM
  // call of this run (never persisted). Used for topic-shift child handover.
  std::string leading_brief;
  std::vector<std::filesystem::path> allowed_dirs;
  std::vector<std::filesystem::path> allowed_read_dirs;
  std::vector<std::filesystem::path> allowed_write_dirs;
  std::vector<std::filesystem::path> denied_dirs;
  // Propagated to ToolContext for tools that enforce mode restrictions at
  // invocation time (Plan/Readonly bash whitelist, Plan MCP list).
  bool plan_mode = false;
  bool read_only_shell = false;
  std::function<bool(const std::string& tool,
                     const std::filesystem::path& target_path,
                     const std::string& reason)>
      approve_outside_path;
  // Dangerous-command handling hooks supplied by the host (GUI/RPC). When
  // request_command_decision is set, the agent waits for the user to approve
  // or deny the dangerous command in the chat card; otherwise it returns a
  // non-blocking approval_required tool result.
  std::function<bool(const std::string& command)> is_command_allowed;
  std::function<bool(const std::string& command)> allow_command;
  std::function<void(const std::string& suggestion_id)>
      prepare_command_decision;
  std::function<std::string(const std::string& suggestion_id,
                            const std::function<bool()>& cancelled)>
      request_command_decision;
};

enum class AgentEventType {
  TextDelta,
  ToolCall,
  ToolResult,
  CommandSuggestion,
  Progress,
  Notice,
  Compaction,
  Usage,
  // Internal marker: the assistant text/tool calls of the current step were
  // committed to the session. Hosts that keep an in-flight snapshot clear it
  // at this point; it is never forwarded to the UI.
  StepCommitted,
};

struct AgentEvent {
  AgentEventType type = AgentEventType::Notice;
  std::string text;
  std::string name;
  std::string detail;
  // Populated for CommandSuggestion events / persisted command_suggestion
  // entries. The chat renders these as a card with Run and Copy buttons.
  std::string suggestion_id;
  std::string command;
  std::string cwd;
  std::string reason;
  // Identifies the queued follow-up consumed by a Notice event named
  // "follow_up" so the host can retire the matching queue entry.
  int follow_up_id = 0;
  bool requires_approval = false;
  llm::Usage usage;
  std::int64_t tokens_before = 0;
  std::int64_t tokens_after = 0;
};

enum class AgentStatus { Completed, MaxTurns, Error, Empty, Canceled };

struct AgentRunResult {
  AgentStatus status = AgentStatus::Completed;
  std::string text;
  int turns = 0;
  int tool_calls = 0;
  int steering_consumed = 0;
  int followups_consumed = 0;
  llm::Usage usage;
  std::string error;
};

using AgentEventCallback = std::function<void(const AgentEvent&)>;

class AgentLoop {
 public:
  AgentLoop(session::Session& session,
            std::shared_ptr<llm::ILlmProvider> provider,
            tools::ToolRegistry tools, ICompactor* compactor,
            AgentConfig config, AgentRunOptions options);

  struct PendingFollowUp {
    int id = 0;
    std::string text;
  };

  void steer(std::string text);
  // Returns the queue id assigned to the follow-up. The id is stable for the
  // lifetime of this run and can be used with cancel_follow_up().
  int follow_up(std::string text);
  // Removes one pending follow-up without stopping the current run.
  bool cancel_follow_up(int id);
  std::vector<PendingFollowUp> pending_follow_ups() const;
  // Stops the run immediately instead of queueing another LLM turn.
  void cancel();
  // Moves the run's session persistence to a detached background file before
  // the next write, so the parent session can be used by another run.
  void request_background_detach(std::filesystem::path path);
  bool has_pending() const;
  std::size_t steering_pending() const;
  std::size_t followup_pending() const;

  std::string model_for(Role role) const;
  const AgentConfig& config() const { return config_; }

  AgentRunResult run(const std::string& prompt,
                     const AgentEventCallback& on_event = {});

 private:
  void apply_steering(AgentRunResult& result,
                      const AgentEventCallback& on_event);
  void apply_background_detach_if_requested();
  bool pop_followup(int& id, std::string& text);
  bool maybe_compact(const std::string& brief,
                     const AgentEventCallback& on_event);
  void record_usage(Role role, const llm::Usage& usage);
  std::string tool_result_message(const llm::ToolCall& call,
                                  const tools::ToolResult& result) const;

  session::Session& session_;
  std::shared_ptr<llm::ILlmProvider> provider_;
  tools::ToolRegistry tools_;
  ICompactor* compactor_ = nullptr;
  AgentConfig config_;
  AgentRunOptions options_;
  std::string static_prefix_;

  mutable std::mutex queue_mutex_;
  std::vector<std::string> steering_;
  std::vector<PendingFollowUp> followups_;
  int next_followup_id_ = 1;
  bool leading_brief_used_ = false;
  std::atomic<bool> abort_requested_{false};
  std::atomic<bool> cancel_requested_{false};
  mutable std::mutex background_mutex_;
  std::atomic<bool> background_detach_requested_{false};
  std::filesystem::path background_detach_path_;
};

}  // namespace kantoku::agent
