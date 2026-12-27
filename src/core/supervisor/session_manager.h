#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/project/graph.h"
#include "core/project/plan.h"
#include "core/project/project.h"
#include "core/session/session.h"

namespace kantoku::exec {
class IProcessRunner;
}

namespace kantoku::supervisor {

struct SessionNodeInfo {
  std::string id;
  std::string parent_id;
  std::string project_id;
  std::string purpose;
  std::vector<std::string> task_ids;
  std::vector<std::string> scope;
  std::string added_by = "user";
  int depth = 0;
  std::string status = "active";
  std::string path;
  int output_version = 0;
  int last_seen_output_version = 0;
  std::vector<std::string> input_ports;
  std::vector<std::string> output_ports;
  int children = 0;
  bool unread = false;
  bool attention = false;
};

struct SessionManagerOptions {
  std::filesystem::path data_dir;
  std::filesystem::path workspace;
  int max_parent_depth = 3;
  int max_plan_sessions = 8;
  bool plan_requires_confirmation = false;
  std::string title_prefix = "kantoku";
  // Optional injected git process runner (tests). When null the manager owns
  // the platform process runner.
  exec::IProcessRunner* process_runner = nullptr;
};

struct SessionManageRequest {
  std::string action;
  std::string purpose;
  std::vector<std::string> task_ids;
  std::string session_id;
  std::string source_session_id;
  std::string entry_id;
  std::string project_id;
  std::string parent_session_id;
  std::string target_project_id;
  std::string title;
  std::string goal;
  std::string harness;
  std::string status;
  std::string message;
  std::string cwd;
  std::vector<std::string> folders;
  bool use_worktree = false;
  bool has_use_worktree = false;
  std::vector<std::string> attachments;
  std::string from_port;
  std::string to_port;
  std::string port_name;
  std::string when;
  std::vector<std::string> scope;
  nlohmann::json output = nlohmann::json::object();
  nlohmann::json ports = nlohmann::json::object();
  nlohmann::json plan = nlohmann::json::object();
  nlohmann::json project = nlohmann::json::object();
  nlohmann::json port_value;
  bool has_project_id = false;
  bool has_source_session_id = false;
  bool has_parent_session_id = false;
  bool approved = false;
  std::string rationale;

  static SessionManageRequest from_json(const nlohmann::json& arguments);
};

struct SessionManageResult {
  bool ok = true;
  bool needs_confirmation = false;
  std::string session_id;
  std::string error_class;
  std::string error;
  std::vector<std::string> next_actions;
  nlohmann::json data = nlohmann::json::object();
};

// Implements the session_manage actions from design §5.4 and §6.0.  The LLM
// only supplies minimal arguments; this class builds the initial context and
// keeps the parent/child graph, Project membership, ports, edges, audit trail
// and depth limit.
class SessionManager {
 public:
  explicit SessionManager(SessionManagerOptions options);

  // Registers the session the supervisor is currently running in.
  void attach_root(session::Session root, std::string purpose = {});

  SessionManageResult handle(const SessionManageRequest& request,
                             const std::string& actor = "supervisor",
                             const std::string& rationale = {});

  const std::map<std::string, SessionNodeInfo>& nodes() const { return nodes_; }
  const SessionNodeInfo* node(const std::string& id) const;
  std::optional<session::Session> session(const std::string& id) const;
  // Header only. Unlike session(), this does not copy the entries, so it is
  // cheap enough to call for every session in a list.
  std::optional<session::SessionHeader> session_header(
      const std::string& id) const;
  // Updates the in-memory copy (and the file) after the harness header of a
  // session changed outside SessionManager::handle.
  bool set_harness(const std::string& id, const std::string& harness,
                   std::string* error = nullptr);
  // Mirrors a header mutation performed by the RPC dispatcher (for example a
  // worktree cwd/mode switch) into the in-memory session cache and disk.
  bool update_session_header(const std::string& id,
                             const session::SessionHeader& header,
                             std::string* error = nullptr);
  bool is_descendant(const std::string& ancestor, const std::string& node) const;
  int depth(const std::string& id) const;
  std::string current_session_id() const { return current_session_id_; }
  std::string parent_summary(const std::string& id) const;
  int compaction_events() const;
  const std::vector<nlohmann::json>& audit_log() const { return audit_; }

  project::ProjectStore& projects() { return projects_; }
  const project::ProjectStore& projects() const { return projects_; }
  project::WorkspaceGraph& graph() { return graph_; }
  const project::WorkspaceGraph& graph() const { return graph_; }

  // Child session ids of a session, in display order.
  std::vector<std::string> children_of(const std::string& id) const;

 private:
  SessionManageResult create(const SessionManageRequest& request,
                             const std::string& actor);
  SessionManageResult fork(const SessionManageRequest& request,
                           const std::string& actor);
  SessionManageResult branch(const SessionManageRequest& request,
                             const std::string& actor);
  SessionManageResult switch_to(const SessionManageRequest& request,
                                const std::string& actor);
  SessionManageResult rename(const SessionManageRequest& request,
                             const std::string& actor);
  SessionManageResult publish(const SessionManageRequest& request,
                              const std::string& actor);
  SessionManageResult archive(const SessionManageRequest& request,
                              const std::string& actor);
  SessionManageResult move(const SessionManageRequest& request,
                           const std::string& actor);
  SessionManageResult send(const SessionManageRequest& request,
                           const std::string& actor);
  SessionManageResult connect(const SessionManageRequest& request,
                              const std::string& actor);
  SessionManageResult handle_plan(const SessionManageRequest& request,
                                  const std::string& actor);
  SessionManageResult handle_ports(const SessionManageRequest& request,
                                   const std::string& actor);
  SessionManageResult handle_project(const SessionManageRequest& request,
                                     const std::string& actor);
  SessionManageResult handle_lifecycle(const SessionManageRequest& request,
                                       const std::string& actor);

  void record_audit(const std::string& action, const std::string& actor,
                    const std::string& rationale, const std::string& session_id,
                    nlohmann::json data = nlohmann::json::object());
  void load_audit_log();
  std::string build_initial_context(const SessionNodeInfo& child,
                                    const SessionNodeInfo* parent) const;
  int subtree_height(const std::string& id) const;
  void refresh_depths();
  void sync_node_from_graph(const std::string& id);
  void sync_all_from_graph();
  void restore_graph_sessions();
  void persist_graph();
  // Reloads a session from its file before a full save().  GUI agent runs
  // append to a separate Session instance; without this, save() would truncate
  // entries written by the active run.
  bool reload_session_from_disk(const std::string& id, std::string* error);
  void apply_deliveries(const project::PublishOutcome& outcome,
                        SessionManageResult* result);
  std::string effective_project(const std::string& id) const;

  SessionManagerOptions options_;
  project::ProjectStore projects_;
  project::WorkspaceGraph graph_;
  std::map<std::string, SessionNodeInfo> nodes_;
  std::map<std::string, session::Session> sessions_;
  std::unique_ptr<exec::IProcessRunner> owned_process_runner_;
  exec::IProcessRunner* process_runner_ = nullptr;
  std::string current_session_id_;
  std::vector<std::pair<std::string, std::string>> edges_;
  std::vector<nlohmann::json> audit_;
};

}  // namespace kantoku::supervisor
