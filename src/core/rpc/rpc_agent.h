#pragma once

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/agent/agent_loop.h"
#include "core/agent/compactor.h"
#include "core/harness/harness_registry.h"
#include "core/llm/provider.h"
#include "core/topic/topic_shift.h"
#include "core/tools/tool_registry.h"

namespace kantoku::rpc {

// Streamed event emitted while a prompt runs.  `type` is the event subtype
// (agent.text_delta, agent.tool_call, ...) and `params` is its payload.
using RpcEventSink =
    std::function<void(const std::string& type, nlohmann::json params)>;

struct AgentPromptRequest {
  std::string session_id;
  std::string prompt;
  std::string model;
  // True when `model` came from the caller instead of a dispatcher default;
  // harness model_role following only applies when it is false.
  bool model_explicit = false;
  // Optional harness to switch to before this run (recorded as a
  // harness_change entry, same as session.harness.set).
  std::string harness;
  std::string provider;
  std::string api_key_spec;
  // Resolved catalog provider overrides (from provider.list entry ids):
  // applied after the built-in provider override.
  // Independent session mode: "build" (default), "plan" (file-writing and
  // shell/side-effect tools removed; session publish remains available), or
  // "readonly" (also removes session publish).
  std::string mode;
  // Kept for protocol compatibility; ignored by the agent runtime now that
  // plan mode no longer permits filesystem writes.
  std::string plan_dir;
  std::string provider_kind;      // "openai" | "anthropic"
  std::string provider_base_url;
  // Provider-specific request headers declared by the catalog
  // (e.g. x-opencode-session). Values may contain {session_id}.
  std::vector<std::pair<std::string, std::string>> provider_headers;
  bool clear_api_key = false;     // anonymous provider: send no Authorization
  int max_turns = 0;
  std::string run_id;
  // Skip the topic-shift check for this prompt (resolve accept/reject and
  // callers that already decided).
  bool skip_topic_check = false;
  // One-shot ephemeral context injected as the first block (never persisted).
  // Used to hand the parent's recent summary to a topic-shift child.
  std::string ephemeral_context;
  std::vector<std::string> allowed_dirs;
  std::vector<std::string> allowed_read_dirs;
  std::vector<std::string> allowed_write_dirs;
  std::vector<std::string> denied_dirs;
  std::function<bool(const std::string& tool,
                     const std::filesystem::path& target_path,
                     const std::string& reason)>
      approve_outside_path;
  std::function<bool(const std::string& command)> is_command_allowed;
  std::function<bool(const std::string& command)> allow_command;
  std::function<void(const std::string& suggestion_id)>
      prepare_command_decision;
  std::function<std::string(const std::string& suggestion_id,
                            const std::function<bool()>& cancelled)>
      request_command_decision;
};

struct SessionTitleOptions {
  std::string model;
  std::string provider;
  std::string api_key_spec;
  std::string provider_kind;
  std::string provider_base_url;
  std::vector<std::pair<std::string, std::string>> provider_headers;
  bool clear_api_key = false;
};

// The agent side of the dispatcher.  The CLI / GUI provide an implementation;
// tests can provide a fake.  Implementations must tolerate steer/follow_up
// being called from another thread while prompt() is running.
class IAgentService {
 public:
  virtual ~IAgentService() = default;

  virtual nlohmann::json prompt(const AgentPromptRequest& request,
                                const RpcEventSink& on_event,
                                std::string* error) = 0;
  // Topic-shift pre-check (harness-switching spec §6.4). Returns true and
  // fills `proposal` when a new session should be proposed for this prompt.
  // Best effort: false is returned when the check is disabled, skipped or
  // fails. Implementations must not run the prompt themselves.
  virtual bool check_topic_shift(const AgentPromptRequest& request,
                                 topic::TopicProposal* proposal,
                                 std::string* error) {
    (void)request;
    (void)proposal;
    (void)error;
    return false;
  }
  // Starts the post-rejection cooldown for a session.
  virtual void note_topic_shift_rejected(const std::string& session_id) {
    (void)session_id;
  }
  virtual bool steer(const std::string& session_id, const std::string& text,
                     std::string* error) = 0;
  virtual bool follow_up(const std::string& session_id,
                         const std::string& text, std::string* error,
                         int* follow_up_id = nullptr) = 0;
  // Removes one pending follow-up from the active run's queue.
  virtual bool cancel_follow_up(const std::string& session_id,
                                int follow_up_id, std::string* error) {
    (void)session_id;
    (void)follow_up_id;
    if (error != nullptr) {
      *error = "cancelling queued follow-ups is not supported by this runtime";
    }
    return false;
  }
  virtual bool cancel(const std::string& session_id, std::string* error) = 0;
  // Stops a backgrounded run by its backgroundId (bg-N).
  virtual bool cancel_background(const std::string& background_id,
                                 std::string* error) {
    (void)background_id;
    if (error != nullptr) {
      *error = "cancelling background runs is not supported by this runtime";
    }
    return false;
  }
  // Detaches the active foreground run into the background so the session is
  // immediately usable while the run finishes and reports back.
  virtual nlohmann::json background(const std::string& session_id,
                                    std::string* error) {
    (void)session_id;
    if (error != nullptr) {
      *error = "backgrounding agent runs is not supported by this runtime";
    }
    return nullptr;
  }
  virtual nlohmann::json status() const = 0;
  // Asks the configured LLM for a short session title summarizing the
  // supplied conversation text. Returns an empty string on failure.
  virtual std::string suggest_session_title(const std::string& content,
                                            const SessionTitleOptions& options,
                                            std::string* error) {
    (void)content;
    (void)options;
    if (error != nullptr) {
      *error = "session title generation is not supported by this runtime";
    }
    return {};
  }
  // Translates chat text into the requested language using the configured
  // provider/model (or per-session override in `options`).
  virtual std::string translate_text(const std::string& text,
                                     const std::string& target_language,
                                     const SessionTitleOptions& options,
                                     std::string* error) {
    (void)text;
    (void)target_language;
    (void)options;
    if (error != nullptr) {
      *error = "chat translation is not supported by this runtime";
    }
    return {};
  }
  // Starts an asynchronous translation and returns its id immediately.
  // Completion is reported through `on_event` as `session.translation_done`
  // or `session.translation_failed`.
  virtual std::string translate_text_async(
      const std::string& text, const std::string& target_language,
      const SessionTitleOptions& options, const RpcEventSink& on_event,
      std::string* error) {
    (void)text;
    (void)target_language;
    (void)options;
    (void)on_event;
    if (error != nullptr) {
      *error = "async chat translation is not supported by this runtime";
    }
    return {};
  }
  // Starts an asynchronous translation + paraphrase of an assistant reply and
  // returns its id immediately. Completion is reported as
  // `session.paraphrase_done` / `_failed`.
  virtual std::string paraphrase_text_async(
      const std::string& text, const std::string& target_language,
      const SessionTitleOptions& options, const RpcEventSink& on_event,
      std::string* error) {
    (void)text;
    (void)target_language;
    (void)options;
    (void)on_event;
    if (error != nullptr) {
      *error = "async chat paraphrase is not supported by this runtime";
    }
    return {};
  }
  // Starts an asynchronous proofread/correction of a user prompt and returns
  // its id immediately. Completion is reported as
  // `session.proofread_done` / `_failed`.
  virtual std::string proofread_text_async(
      const std::string& text, const SessionTitleOptions& options,
      const RpcEventSink& on_event, std::string* error) {
    (void)text;
    (void)options;
    (void)on_event;
    if (error != nullptr) {
      *error = "async prompt proofreading is not supported by this runtime";
    }
    return {};
  }
  // Summarizes the session context on demand and persists a compaction entry.
  virtual nlohmann::json summarize_context(const std::string& session_id,
                                           std::string* error) {
    (void)session_id;
    if (error != nullptr) {
      *error = "context summarization is not supported by this runtime";
    }
    return nullptr;
  }
};

struct SessionAgentServiceOptions {
  std::filesystem::path data_dir;
  std::filesystem::path workspace;
  platform::IHttpClient* http = nullptr;  // not owned
  std::shared_ptr<llm::ILlmProvider> provider;
  agent::AgentConfig config;
  // Full tool registry: the harness narrows it per run.
  tools::ToolRegistry tools;
  // Harness definitions. When empty the legacy single-prefix behavior is
  // kept (coding-equivalent).
  harness::HarnessRegistry harness_registry;
  // Lines rendered into the harness prompt (already formatted).
  std::vector<std::string> skill_index_lines;
  agent::ICompactor* compactor = nullptr;  // not owned
  // Fallback system prefix used when the registry has no definition for the
  // effective harness.
  std::string system_prefix;
};

// Agent service backed by the real AgentLoop: loads the session from disk,
// runs one prompt, streams AgentEvents as RPC events and saves the session.
// Prompts from different sessions run independently and concurrently; at most
// one prompt per session may be in flight, and steer / follow_up / cancel
// target the run belonging to the given session.
class SessionAgentService final : public IAgentService {
 public:
  explicit SessionAgentService(SessionAgentServiceOptions options);
  ~SessionAgentService() override;

  nlohmann::json prompt(const AgentPromptRequest& request,
                        const RpcEventSink& on_event,
                        std::string* error) override;
  nlohmann::json background(const std::string& session_id,
                            std::string* error) override;
  bool check_topic_shift(const AgentPromptRequest& request,
                         topic::TopicProposal* proposal,
                         std::string* error) override;
  void note_topic_shift_rejected(const std::string& session_id) override;
  bool steer(const std::string& session_id, const std::string& text,
             std::string* error) override;
  bool follow_up(const std::string& session_id, const std::string& text,
                 std::string* error, int* follow_up_id = nullptr) override;
  bool cancel_follow_up(const std::string& session_id, int follow_up_id,
                        std::string* error) override;
  bool cancel(const std::string& session_id, std::string* error) override;
  bool cancel_background(const std::string& background_id,
                         std::string* error) override;
  nlohmann::json status() const override;
  std::string suggest_session_title(const std::string& content,
                                    const SessionTitleOptions& options,
                                    std::string* error) override;
  std::string translate_text(const std::string& text,
                             const std::string& target_language,
                             const SessionTitleOptions& options,
                             std::string* error) override;
  std::string translate_text_async(const std::string& text,
                                   const std::string& target_language,
                                   const SessionTitleOptions& options,
                                   const RpcEventSink& on_event,
                                   std::string* error) override;
  std::string paraphrase_text_async(const std::string& text,
                                    const std::string& target_language,
                                    const SessionTitleOptions& options,
                                    const RpcEventSink& on_event,
                                    std::string* error) override;
  std::string proofread_text_async(const std::string& text,
                                   const SessionTitleOptions& options,
                                   const RpcEventSink& on_event,
                                   std::string* error) override;
  nlohmann::json summarize_context(const std::string& session_id,
                                   std::string* error) override;

  const agent::AgentConfig& config() const { return options_.config; }
  bool update_config(agent::AgentConfig new_config, std::string* error);

 private:
  std::shared_ptr<agent::AgentLoop> active_loop(
      const std::string& session_id, std::string* error) const;
  // Returns true when delivery was deferred because the parent session is
  // still busy with a foreground run or summarization.
  bool deliver_background_result(const std::string& parent_session_id,
                                 const std::string& background_id,
                                 const nlohmann::json& payload);
  void append_background_notification(const std::string& parent_session_id,
                                      const nlohmann::json& item);
  // Must be called with mutex_ held. Returns the background ids that were
  // written out from the pending queue.
  std::vector<std::string> drain_pending_background_notifications_locked(
      const std::string& session_id);
  void reap_finished_background_threads();
  void reap_finished_transform_threads();
  enum class TextTransformKind { Translate, Paraphrase, Proofread };
  std::string transform_text_async(TextTransformKind kind,
                                   const std::string& text,
                                   const std::string& target_language,
                                   const SessionTitleOptions& options,
                                   const RpcEventSink& on_event,
                                   std::string* error);
  std::string transform_text_impl(TextTransformKind kind,
                                  const std::string& text,
                                  const std::string& target_language,
                                  const SessionTitleOptions& options,
                                  const std::atomic<bool>* cancelled,
                                  std::string* error);
  bool resolve_text_llm(const SessionTitleOptions& options,
                        std::shared_ptr<llm::ILlmProvider>* provider,
                        std::string* model, std::string* error);

  SessionAgentServiceOptions options_;
  struct RunControl {
    std::mutex mutex;
    std::condition_variable cv;
    bool background_requested = false;
    bool finished = false;
    std::string background_id;
    std::string background_path;
    std::atomic<bool> backgrounded{false};
    nlohmann::json response;
    std::string prompt_error;
  };
  struct ActiveRun {
    std::shared_ptr<agent::AgentLoop> loop;
    std::string session_id;
    std::string run_id;
    // Uncommitted assistant text of the current LLM step. Lets a reloaded page
    // resume the in-flight stream without duplicating persisted messages.
    std::string partial_text;
    // Lightweight live state for the Workers panel: what the run is doing
    // right now (starting / thinking / tool / streaming) and the latest tool
    // or progress plan it reported.
    std::string phase = "starting";
    std::string last_tool;
    std::string last_arguments;
    nlohmann::json progress = nullptr;
    std::shared_ptr<RunControl> control;
    bool completed = false;
  };

  ActiveRun* find_run_locked(const std::string& session_id,
                             const std::shared_ptr<RunControl>& control);

  mutable std::mutex mutex_;
  std::map<std::string, ActiveRun> active_runs_;
  std::map<std::string, ActiveRun> background_runs_;
  std::map<std::string, std::vector<nlohmann::json>>
      pending_background_notifications_;
  // A spawned worker thread plus the flags used to reap it once finished and
  // (for translations) to cancel its in-flight LLM request on shutdown.
  struct TrackedThread {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> finished;
    std::shared_ptr<std::atomic<bool>> cancelled;
  };
  std::mutex background_threads_mutex_;
  std::vector<TrackedThread> background_threads_;
  std::mutex transform_threads_mutex_;
  std::vector<TrackedThread> transform_threads_;
  int transform_seq_ = 0;
  std::mutex background_file_mutex_;
  int background_seq_ = 0;
  // Sessions with an in-flight summarize_context() call. Kept separate from
  // active_runs_ so status() does not report an agent run, while prompt()
  // still refuses to overwrite the same session file concurrently.
  std::set<std::string> summarizing_sessions_;
  // Session of the most recently started run, used for the legacy top-level
  // status fields while `activeRuns` carries every concurrent run.
  std::string latest_active_session_;
  int runs_ = 0;
  // Absolute user-turn count until which topic-shift proposals are suppressed
  // for a session (set when the user rejects a proposal).
  std::map<std::string, int> topic_cooldown_until_;
};

}  // namespace kantoku::rpc
