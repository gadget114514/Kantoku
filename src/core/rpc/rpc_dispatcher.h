#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/project/graph.h"
#include "core/project/project.h"
#include "core/session/session_store.h"
#include "core/harness/harness_registry.h"
#include "core/proxy/llm_proxy.h"
#include "core/rpc/pty_host.h"
#include "core/rpc/rpc_agent.h"
#include "core/rpc/rpc_protocol.h"
#include "core/supervisor/policy.h"
#include "core/supervisor/session_manager.h"
#include "core/task/task.h"

namespace kantoku::mcp {
class McpManager;
}

namespace kantoku::recall {
class RecallService;
}

namespace kantoku::supervisor {
class IEventSource;
}

namespace kantoku::rpc {

// Receives fully-formed notification documents (event pushes).
using RpcNotificationSink = std::function<void(const nlohmann::json&)>;

class RpcPtyService;
class CatalogRpcService;

struct RpcDispatcherOptions {
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  // Directory holding catalog_loaders.json / catalog/ / providers.override.json.
  // Empty selects the platform config dir (the normal GUI/CLI behavior).
  std::filesystem::path catalog_config_dir;
  // Optional catalog key-store / secret-resolver overrides for tests. Empty
  // fields use the real KeyStore and platform secret resolution.
  std::function<bool(std::string_view, std::string_view)> catalog_key_write;
  std::function<std::optional<std::string>(std::string_view)> catalog_key_read;
  std::function<bool(std::string_view)> catalog_key_erase;
  std::function<std::optional<std::string>(std::string_view)>
      catalog_resolve_secret;
  // Optional key store folder / legacy credential backend overrides for the
  // secrets.* RPC. Tests inject fakes so they never touch the real private
  // folder or Windows Credential Manager; empty values use the real ones.
  std::filesystem::path secrets_dir;
  std::function<std::optional<std::string>(std::string_view)> credential_read;
  std::function<bool(std::string_view)> credential_erase;
  // Default session used when a request omits sessionId.
  std::string session_id;
  std::string model;
  // Allow loading workspace-local MCP servers and harness overrides. Off by
  // default: a cloned repository must be trusted explicitly.
  bool workspace_trusted = false;
  mcp::McpManager* mcp = nullptr;
  recall::RecallService* recall = nullptr;
  // Optional externally owned gate; the dispatcher owns one when null.
  supervisor::ApprovalGate* approvals = nullptr;
  IAgentService* agent = nullptr;
  // Harness definitions for harness.list / session.harness.*. When empty the
  // dispatcher loads the built-ins plus data_dir/workspace definitions itself.
  harness::HarnessRegistry harness_registry;
  int max_session_entries = 200;
};

// Single entry point for command dispatch and event subscription shared by
// `kantoku-cli --mode rpc` and the WebView native bridge (design 7.1 / 9.2).
//
// Requests are JSON-RPC 2.0 objects with a `method` such as "session.create".
// Responses carry either `result` or `error`.  Event pushes are notifications
// with method "event" and a `params.type` such as "agent.text_delta".
//
// The dispatcher owns the SessionManager and TaskStore for its workspace;
// surrounding components (the supervisor loop, worker runtime, GUI bridge)
// should use sessions() / tasks() so there is exactly one in-memory state.
// What the stored-session reads need from one session: its header, its tree
// shape and its usage values. Built once per session version (see
// session::store_version) and reused until the session changes.
struct StoredSessionSnapshot {
  session::StoredVersion version;
  nlohmann::json header;
  std::string activeLeaf;
  std::vector<session::GraphRow> rows;
  std::vector<session::StoredUsageValue> usage;
};

class RpcDispatcher {
 public:
  // Told when a request waited for, or held, the dispatcher's state lock for
  // long enough to matter: method name, wait and hold times in milliseconds.
  using LockObserver = std::function<void(std::string_view method,
                                          std::int64_t waitMs,
                                          std::int64_t holdMs)>;
  void set_lock_observer(LockObserver observer) {
    lock_observer_ = std::move(observer);
  }

  explicit RpcDispatcher(RpcDispatcherOptions options);
  ~RpcDispatcher();

  RpcDispatcher(const RpcDispatcher&) = delete;
  RpcDispatcher& operator=(const RpcDispatcher&) = delete;

  // Handles one decoded message.  Returns a response for requests and
  // nullopt for notifications.  Event pushes go to the event sink.
  std::optional<nlohmann::json> handle(const nlohmann::json& message);

  // Convenience for JSONL transports: decode, dispatch and return the
  // response document (if any).  Events still go to the sink.
  std::optional<nlohmann::json> handle_line(std::string_view line,
                                            RpcError* parse_error = nullptr);

  void set_event_sink(RpcNotificationSink sink);
  void emit_event(const std::string& type, nlohmann::json params = {});
  std::int64_t event_sequence() const { return event_seq_; }

  // Drains pending events from a core event source (for example the
  // TaskWorkerRuntime used by the supervisor loop) and pushes each one as an
  // `event` notification of type `supervisor.<kind>`.  Returns the number of
  // events forwarded.
  int pump_events(supervisor::IEventSource& source, int max_events = 16);

  bool stop_requested() const { return stop_; }
  void request_stop() {
    stop_ = true;
    approval_cv_.notify_all();
    if (proxy_) {
      proxy_->stop();
    }
  }

  void set_agent_service(IAgentService* agent) { agent_ = agent; }
  IAgentService* agent_service() { return agent_; }
  void set_default_model(std::string model) {
    std::lock_guard<std::mutex> guard(state_mutex_);
    options_.model = std::move(model);
  }
  const std::filesystem::path& data_dir() const { return options_.data_dir; }
  const std::filesystem::path& workspace() const { return options_.workspace; }

  // Connects the optional PTY backend (kantoku_pty).  When no factory is set
  // the pty.* methods stay registered but answer Unsupported.  The dispatcher
  // owns the service and stops it before destruction.
  void set_pty_host_factory(PtyHostFactory factory);

  supervisor::SessionManager& sessions() { return sessions_; }
  const supervisor::SessionManager& sessions() const { return sessions_; }
  task::TaskStore& tasks() { return tasks_; }
  const task::TaskStore& tasks() const { return tasks_; }
  project::ProjectStore& projects() { return sessions_.projects(); }
  project::WorkspaceGraph& graph() { return sessions_.graph(); }
  supervisor::ApprovalGate& approvals() { return *approvals_; }
  mcp::McpManager* mcp() { return mcp_; }

  const std::string& default_session_id() const { return default_session_id_; }
  void set_default_session_id(std::string id) {
    default_session_id_ = std::move(id);
  }

  // Shared serialization of SessionManager results.
  static nlohmann::json session_manage_result_json(
      const supervisor::SessionManageResult& result);

  // Thread-safe entry point for in-process tools (for example the `session`
  // tool's `publish` subcommand).  Serializes with the RPC state mutex and
  // returns a {ok, error, errorClass, data} envelope instead of throwing.
  nlohmann::json session_action(const std::string& action,
                                nlohmann::json params,
                                const std::string& actor = "agent");

  // Method names understood by handle().  Used by docs and tests.
  std::vector<std::string> method_names() const;

 private:
  using Handler = std::function<nlohmann::json(const nlohmann::json&)>;

  void register_methods();
  void register_method(std::string method, Handler handler);

  // Namespace handlers.
  nlohmann::json workspace_status(const nlohmann::json& params);
  nlohmann::json workspace_graph(const nlohmann::json& params);
  nlohmann::json workspace_list(const nlohmann::json& params);
  nlohmann::json workspace_trust_get(const nlohmann::json& params);
  nlohmann::json workspace_trust_set(const nlohmann::json& params);
  nlohmann::json workspace_trust_list(const nlohmann::json& params);
  nlohmann::json workspace_pin(const nlohmann::json& params);

  nlohmann::json memory_query(const nlohmann::json& params);
  nlohmann::json skill_list(const nlohmann::json& params);
  nlohmann::json skill_load(const nlohmann::json& params);

  nlohmann::json project_list(const nlohmann::json& params);
  nlohmann::json project_get(const nlohmann::json& params);
  nlohmann::json project_create(const nlohmann::json& params);
  nlohmann::json project_update(const nlohmann::json& params);
  nlohmann::json project_pin(const nlohmann::json& params);
  nlohmann::json project_archive(const nlohmann::json& params);
  nlohmann::json project_merge(const nlohmann::json& params);

  nlohmann::json session_list(const nlohmann::json& params);
  nlohmann::json session_get(const nlohmann::json& params);
  nlohmann::json session_use(const nlohmann::json& params);
  nlohmann::json session_read(const nlohmann::json& params);
  nlohmann::json session_tree(const nlohmann::json& params);
  nlohmann::json session_command_run(const nlohmann::json& params);
  nlohmann::json session_command_decide(const nlohmann::json& params);
  void ensure_command_allowlist_loaded_locked();
  bool command_is_allowlisted(const std::string& command);
  bool allowlist_command(const std::string& command);
  nlohmann::json session_output(const nlohmann::json& params);
  nlohmann::json session_pin(const nlohmann::json& params);
  nlohmann::json session_set_status(const nlohmann::json& params);
  nlohmann::json session_layout(const nlohmann::json& params);
  nlohmann::json session_harness_get(const nlohmann::json& params);
  nlohmann::json session_harness_set(const nlohmann::json& params);
  nlohmann::json session_manage(const std::string& action,
                                nlohmann::json params,
                                const std::string& actor = "user");

  nlohmann::json harness_list(const nlohmann::json& params);

  nlohmann::json port_list(const nlohmann::json& params);
  nlohmann::json port_set(const nlohmann::json& params);

  nlohmann::json task_list(const nlohmann::json& params);
  nlohmann::json task_get(const nlohmann::json& params);
  nlohmann::json task_create(const nlohmann::json& params);
  nlohmann::json task_update(const nlohmann::json& params);
  nlohmann::json task_delete(const nlohmann::json& params);
  nlohmann::json task_set_status(const nlohmann::json& params);
  nlohmann::json task_dependency(const std::string& action,
                                 const nlohmann::json& params);
  nlohmann::json task_import(const nlohmann::json& params);
  nlohmann::json task_events(const nlohmann::json& params);

  nlohmann::json agent_prompt(const nlohmann::json& params);
  nlohmann::json topic_shift_resolve(const nlohmann::json& params);
  nlohmann::json run_agent_prompt(const AgentPromptRequest& request);
  nlohmann::json agent_background(const nlohmann::json& params);
  nlohmann::json agent_control(const std::string& action,
                               const nlohmann::json& params);
  nlohmann::json agent_status(const nlohmann::json& params);

  nlohmann::json mcp_list(const nlohmann::json& params);
  nlohmann::json mcp_enable(const nlohmann::json& params, bool enable);
  nlohmann::json mcp_register(const nlohmann::json& params);
  nlohmann::json mcp_tools(const nlohmann::json& params);
  nlohmann::json mcp_call(const nlohmann::json& params);

  nlohmann::json escalate_list(const nlohmann::json& params);
  nlohmann::json escalate_get(const nlohmann::json& params);
  nlohmann::json escalate_create(const nlohmann::json& params);
  nlohmann::json escalate_answer(const nlohmann::json& params);

  nlohmann::json triage_list(const nlohmann::json& params);
  nlohmann::json triage_create(const nlohmann::json& params);
  nlohmann::json triage_resolve(const nlohmann::json& params);

  nlohmann::json usage_get(const nlohmann::json& params);

  nlohmann::json catalog_list_loaders(const nlohmann::json& params);
  nlohmann::json catalog_load(const nlohmann::json& params);
  nlohmann::json catalog_commit(const nlohmann::json& params);
  nlohmann::json catalog_discard(const nlohmann::json& params);
  nlohmann::json catalog_open_definition(const nlohmann::json& params);
  nlohmann::json catalog_reload(const nlohmann::json& params);
  nlohmann::json catalog_providers(const nlohmann::json& params);
  nlohmann::json catalog_open_key_page(const nlohmann::json& params);
  nlohmann::json catalog_open_url(const nlohmann::json& params);
  nlohmann::json catalog_models(const nlohmann::json& params);
  nlohmann::json catalog_set_key(const nlohmann::json& params);
  nlohmann::json catalog_delete_key(const nlohmann::json& params);
  nlohmann::json catalog_probe(const nlohmann::json& params);
  nlohmann::json catalog_use(const nlohmann::json& params);
  nlohmann::json provider_list(const nlohmann::json& params);
  nlohmann::json provider_resolve(const nlohmann::json& params);

  nlohmann::json proxy_status(const nlohmann::json& params);
  nlohmann::json proxy_config_get(const nlohmann::json& params);
  nlohmann::json proxy_config_set(const nlohmann::json& params);
  nlohmann::json proxy_start(const nlohmann::json& params);
  nlohmann::json proxy_stop(const nlohmann::json& params);

  nlohmann::json secrets_migrate_credentials(const nlohmann::json& params);

  nlohmann::json approval_list(const nlohmann::json& params);
  nlohmann::json approval_decide(const nlohmann::json& params);

  nlohmann::json pty_spawn(const nlohmann::json& params);
  nlohmann::json pty_write(const nlohmann::json& params);
  nlohmann::json pty_resize(const nlohmann::json& params);
  nlohmann::json pty_attach(const nlohmann::json& params);
  nlohmann::json pty_detach(const nlohmann::json& params);
  nlohmann::json pty_kill(const nlohmann::json& params);
  nlohmann::json pty_list(const nlohmann::json& params);

  nlohmann::json rpc_ping(const nlohmann::json& params);
  nlohmann::json rpc_version(const nlohmann::json& params);
  nlohmann::json rpc_shutdown(const nlohmann::json& params);

  nlohmann::json gui_fs_roots(const nlohmann::json& params);
  nlohmann::json gui_fs_list(const nlohmann::json& params);
  nlohmann::json gui_fs_read(const nlohmann::json& params);
  nlohmann::json gui_fs_reveal(const nlohmann::json& params);

  SessionTitleOptions text_llm_options(const nlohmann::json& params) const;
  nlohmann::json session_generate_title(const nlohmann::json& params);
  nlohmann::json session_translate_text(const nlohmann::json& params);
  nlohmann::json session_paraphrase_text(const nlohmann::json& params);
  nlohmann::json session_proofread_text(const nlohmann::json& params);
  nlohmann::json session_summarize_context(const nlohmann::json& params);

  nlohmann::json worktree_detect(const nlohmann::json& params);
  nlohmann::json worktree_status(const nlohmann::json& params);
  nlohmann::json worktree_attach(const nlohmann::json& params);
  nlohmann::json worktree_detach(const nlohmann::json& params);
  nlohmann::json worktree_close(const nlohmann::json& params);
  nlohmann::json worktree_orphans(const nlohmann::json& params);
  nlohmann::json worktree_prune(const nlohmann::json& params);
  // Shared detach/close implementation; state_mutex_ must be held by caller.
  nlohmann::json leave_worktree_locked(const std::string& id, bool closing,
                                       const std::string& action,
                                       const std::string& message);

  // Resolves params.sessionId, falling back to the dispatcher default.
  std::string session_id_param(const nlohmann::json& params) const;
  std::optional<session::Session> load_session(const std::string& id,
                                              std::string* error = nullptr) const;

  RpcDispatcherOptions options_;
  harness::HarnessRegistry harness_registry_;
  std::vector<std::string> harness_errors_;
  supervisor::SessionManager sessions_;
  task::TaskStore tasks_;
  supervisor::ApprovalGate owned_approvals_;
  supervisor::ApprovalGate* approvals_ = nullptr;
  mcp::McpManager* mcp_ = nullptr;
  recall::RecallService* recall_ = nullptr;
  IAgentService* agent_ = nullptr;
  std::unique_ptr<RpcPtyService> pty_;
  std::unique_ptr<CatalogRpcService> catalog_;
  std::unique_ptr<proxy::LlmProxyServer> proxy_;

  std::map<std::string, Handler> methods_;
  std::string default_session_id_;

  // Topic-shift proposals awaiting session.topic_shift.resolve (expire after
  // 30 minutes).
  struct TopicProposalState {
    topic::TopicProposal proposal;
    AgentPromptRequest request;
    std::chrono::steady_clock::time_point created_at;
  };
  std::mutex topic_mutex_;
  std::map<std::string, TopicProposalState> topic_proposals_;
  std::uint64_t topic_proposal_seq_ = 0;

  mutable std::mutex state_mutex_;
  LockObserver lock_observer_;
  // Stored-session snapshots by session file, under their own mutex so that
  // reads do not wait for state_mutex_.
  std::shared_ptr<const StoredSessionSnapshot> stored_snapshot(
      const std::filesystem::path& path) const;
  mutable std::mutex stored_cache_mutex_;
  mutable std::map<std::string, std::shared_ptr<const StoredSessionSnapshot>>
      stored_cache_;
  std::mutex approval_wait_mutex_;
  std::condition_variable approval_cv_;
  std::map<std::string, std::vector<std::filesystem::path>>
      approved_outside_dirs_;
  // Dangerous-command approval state. Pending decisions are keyed by the
  // command_suggestion entry id and protected by state_mutex_ (waiters use
  // approval_cv_). The "always allow" list is persisted in
  // <data_dir>/command-allowlist.json.
  std::map<std::string, std::string> pending_command_decisions_;
  std::mutex command_allowlist_mutex_;
  bool command_allowlist_loaded_ = false;
  std::set<std::string> command_allowlist_;
  mutable std::mutex event_mutex_;
  RpcNotificationSink event_sink_;
  std::int64_t event_seq_ = 0;
  std::atomic<bool> stop_{false};
};

}  // namespace kantoku::rpc
