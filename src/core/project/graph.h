#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/project/ports.h"

namespace kantoku::project {

// Latest value written to one output port.  Versions are per port
// (`auth_api@v3`, design §6.0.3 (3)).
struct PortValue {
  int version = 0;
  nlohmann::json value;
  std::string updatedAt;
};

// One value received on an input port, with the version that produced it
// (design §6.0.3 (6)).
struct ReceivedInput {
  std::string fromSession;
  std::string port;
  int version = 0;
  nlohmann::json value;
  std::string at;
  std::vector<std::string> attachments;
};

// A Session node in the Workspace graph (design §6.0.6).
struct SessionNode {
  std::string sessionId;
  std::string parentSessionId;
  std::string projectId;  // empty means directly under the Workspace
  std::string purpose;
  std::vector<std::string> scope;
  std::string addedBy = "user";  // user | plan | dynamic | spawn
  bool pinned = false;
  int pinOrder = 0;
  std::string status = "active";  // active | idle | dormant | archived
  int lastSeenOutputVersion = 0;
  int outputVersion = 0;
  bool attention = false;
  std::optional<double> layoutX;
  std::optional<double> layoutY;
  std::vector<PortDefinition> inPorts;
  std::vector<PortDefinition> outPorts;
  std::map<std::string, PortValue> outValues;
  std::map<std::string, std::vector<ReceivedInput>> inValues;
  std::map<std::string, int> portFailures;  // runtime only
  std::string updatedAt;

  nlohmann::json to_json() const;
  static SessionNode from_json(const nlohmann::json& value);
  bool unread() const { return outputVersion > lastSeenOutputVersion; }
};

// A connection between an upstream output port and a downstream input port
// (design §6.0.1).
struct GraphEdge {
  std::string fromSession;
  std::string fromPort;
  std::vector<std::string> select;  // built-in output selection
  std::string toSession;
  std::string toPort;
  std::string when = "every_publish";
  bool broken = false;
  std::string brokenReason;

  nlohmann::json to_json() const;
  static GraphEdge from_json(const nlohmann::json& value);
  std::string from_label() const;
  std::string to_label() const;
};

struct Delivery {
  std::string fromSession;
  std::string fromPort;
  std::string toSession;
  std::string toPort;
  std::string when;
  int version = 0;
  bool diff = false;
  bool wake = true;
  nlohmann::json value;
  std::string content;
  std::vector<std::string> attachments;
};

struct PublishOutcome {
  bool ok = true;
  bool updated = false;
  std::string error;
  std::string error_class;
  std::vector<std::string> next_actions;
  bool reprompt = false;
  std::vector<std::string> escalatedPorts;
  std::vector<Delivery> deliveries;
  int outputVersion = 0;
  nlohmann::json portVersions = nlohmann::json::object();
};

// Workspace-wide Session graph persisted in `<data-dir>/graph.json`
// (design §6.0.6).  Session membership is the root session's projectId
// (empty = Workspace direct) plus a child's parentSessionId.
class WorkspaceGraph {
 public:
  WorkspaceGraph(std::filesystem::path data_dir,
                 std::filesystem::path workspace = {});

  std::filesystem::path path() const;
  bool load(std::string* error = nullptr);
  bool save(std::string* error = nullptr) const;
  bool loaded() const { return loaded_; }

  std::map<std::string, SessionNode>& nodes() { return nodes_; }
  const std::map<std::string, SessionNode>& nodes() const { return nodes_; }
  std::vector<GraphEdge>& edges() { return edges_; }
  const std::vector<GraphEdge>& edges() const { return edges_; }

  SessionNode* find(const std::string& session_id);
  const SessionNode* find(const std::string& session_id) const;

  // Inserts a node or refreshes its static fields while keeping runtime port
  // state.  Returns the effective node.
  SessionNode& upsert(const SessionNode& node);
  bool remove(const std::string& session_id);

  std::string project_of(const std::string& session_id) const;
  std::vector<std::string> children(const std::string& parent_id) const;
  std::vector<std::string> descendants(const std::string& session_id) const;
  std::vector<std::string> roots() const;
  std::vector<std::string> in_project(const std::string& project_id) const;
  bool is_descendant(const std::string& ancestor,
                     const std::string& session_id) const;

  bool set_project(const std::string& session_id, const std::string& project_id,
                   std::string* error = nullptr);
  bool set_parent(const std::string& session_id,
                  const std::string& parent_id,
                  std::string* error = nullptr);
  bool set_layout(const std::string& session_id,
                  std::optional<double> layout_x,
                  std::optional<double> layout_y,
                  std::string* error = nullptr);
  std::vector<std::string> clear_layouts(const std::string& project_id = {});

  // Validates kinds and rejects cycles (design §6.0.1).
  bool connect(GraphEdge edge, std::string* error = nullptr,
               std::string* warning = nullptr);
  bool disconnect(const std::string& from_session, const std::string& from_port,
                  const std::string& to_session,
                  const std::string& to_port);
  void recompute_broken_edges();

  // Writes ports and fans the result out along edges and the implicit
  // child->parent connection.  Does not persist; call save() afterwards.
  PublishOutcome publish(
      const std::string& session_id,
      const std::map<std::string, nlohmann::json>& ports,
      const std::vector<std::string>& attachments = {});

  bool set_input(const std::string& session_id, const std::string& port,
                 const nlohmann::json& value, const std::string& from,
                 std::string* error = nullptr,
                 const std::vector<std::string>& attachments = {});
  bool required_satisfied(const std::string& session_id) const;
  std::vector<std::string> missing_required(
      const std::string& session_id) const;

  // ● active, ! needs attention, * unread, ○ idle, empty dormant/archived
  // (design §6.0.2).
  std::string status_symbol(const std::string& session_id) const;
  std::string status_label(const std::string& session_id) const;
  bool mark_seen(const std::string& session_id);
  bool set_status(const std::string& session_id, const std::string& status);
  bool wake(const std::string& session_id);

  std::vector<std::string> ordered_in_project(
      const std::string& project_id) const;
  std::vector<std::string> ordered_children(
      const std::string& parent_id) const;
  std::vector<std::string> ordered_roots() const;

  std::optional<PortDefinition> output_port(
      const std::string& session_id, const std::string& name) const;
  std::optional<PortDefinition> input_port(const std::string& session_id,
                                          const std::string& name) const;

 private:
  std::string normalize_port_name(std::string name) const;
  std::optional<PortDefinition> resolve_port(const SessionNode& node,
                                             bool output,
                                             const std::string& name) const;
  nlohmann::json compute_diff(const nlohmann::json& old_value,
                              const nlohmann::json& new_value) const;
  bool when_matches(const GraphEdge& edge, const std::string& port,
                    const PortValue& value,
                    const SessionNode& target) const;
  bool edge_reaches(const std::string& from, const std::string& to) const;

  std::filesystem::path data_dir_;
  std::filesystem::path workspace_;
  std::map<std::string, SessionNode> nodes_;
  std::vector<GraphEdge> edges_;
  bool loaded_ = false;
};

// Parses "sess.out.auth_api" or {session, select:[...]} forms used in
// graph.json (design §6.0.6).
struct EdgeEndpoint {
  std::string session;
  std::string direction;  // in | out
  std::string port;
  std::vector<std::string> select;
};
std::optional<EdgeEndpoint> parse_edge_endpoint(const nlohmann::json& value);
nlohmann::json edge_endpoint_to_json(const std::string& session,
                                     const std::string& direction,
                                     const std::string& port,
                                     const std::vector<std::string>& select);

}  // namespace kantoku::project
