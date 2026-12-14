#include "core/project/graph.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>

#include "core/session/session.h"

namespace kantoku::project {
namespace {

std::string string_field(const nlohmann::json& value, const char* key) {
  if (!value.is_object() || !value.contains(key) || !value.at(key).is_string()) {
    return {};
  }
  return value.at(key).get<std::string>();
}

std::string normalize_slashes(std::string value) {
  std::replace(value.begin(), value.end(), '\\', '/');
  return value;
}

std::string strip_direction(const std::string& name) {
  if (name.rfind("in.", 0) == 0 || name.rfind("out.", 0) == 0) {
    return name.substr(name.find('.') + 1);
  }
  return name;
}

bool decision_has_key(const nlohmann::json& value, const std::string& key) {
  const nlohmann::json items =
      value.is_array() ? value
                       : (value.is_object() && value.contains("decisions")
                              ? value.at("decisions")
                              : nlohmann::json::array());
  for (const auto& item : items) {
    if (!item.is_object()) {
      continue;
    }
    for (const char* field : {"key", "decision", "id", "name"}) {
      if (item.contains(field) && item.at(field).is_string() &&
          item.at(field).get<std::string>() == key) {
        return true;
      }
    }
  }
  return false;
}

std::vector<std::string> artifact_paths(const nlohmann::json& value) {
  std::vector<std::string> paths;
  if (value.is_string()) {
    paths.push_back(value.get<std::string>());
  } else if (value.is_array()) {
    for (const auto& item : value) {
      if (item.is_string()) {
        paths.push_back(item.get<std::string>());
      }
    }
  }
  return paths;
}

bool read_json(const std::filesystem::path& path, nlohmann::json* out,
               std::string* error) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to open " + path.string();
    }
    return false;
  }
  try {
    stream >> *out;
  } catch (const std::exception& exception) {
    if (error != nullptr) {
      *error = "invalid json in " + path.string() + ": " + exception.what();
    }
    return false;
  }
  return true;
}

bool write_json(const std::filesystem::path& path, const nlohmann::json& value,
                std::string* error) {
  std::error_code code;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), code);
  }
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to open " + path.string() + " for writing";
    }
    return false;
  }
  stream << value.dump(2) << "\n";
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to write " + path.string();
    }
    return false;
  }
  return true;
}

}  // namespace

nlohmann::json SessionNode::to_json() const {
  nlohmann::json ports = {{"in", nlohmann::json::array()},
                          {"out", nlohmann::json::array()}};
  for (const auto& port : inPorts) {
    ports["in"].push_back(port.to_json());
  }
  for (const auto& port : outPorts) {
    ports["out"].push_back(port.to_json());
  }
  nlohmann::json value = {
      {"sessionId", sessionId},
      {"purpose", purpose},
      {"addedBy", addedBy},
      {"pinned", pinned},
      {"pinOrder", pinOrder},
      {"status", status},
      {"lastSeenOutputVersion", lastSeenOutputVersion},
      {"outputVersion", outputVersion},
      {"attention", attention},
      {"ports", ports},
  };
  value["projectId"] = projectId.empty() ? nlohmann::json(nullptr)
                                          : nlohmann::json(projectId);
  if (!parentSessionId.empty()) {
    value["parentSessionId"] = parentSessionId;
  }
  if (!scope.empty()) {
    value["scope"] = scope;
  }
  if (layoutX.has_value() && std::isfinite(*layoutX)) {
    value["layoutX"] = *layoutX;
  }
  if (layoutY.has_value() && std::isfinite(*layoutY)) {
    value["layoutY"] = *layoutY;
  }
  if (!updatedAt.empty()) {
    value["updatedAt"] = updatedAt;
  }
  if (!outValues.empty()) {
    nlohmann::json outputs = nlohmann::json::object();
    for (const auto& [name, item] : outValues) {
      outputs[name] = {{"version", item.version},
                       {"value", item.value},
                       {"updatedAt", item.updatedAt}};
    }
    value["outValues"] = std::move(outputs);
  }
  if (!inValues.empty()) {
    nlohmann::json inputs = nlohmann::json::object();
    for (const auto& [name, list] : inValues) {
      nlohmann::json items = nlohmann::json::array();
      for (const auto& item : list) {
        nlohmann::json entry = {{"fromSession", item.fromSession},
                                {"port", item.port},
                                {"version", item.version},
                                {"value", item.value},
                                {"at", item.at}};
        if (!item.attachments.empty()) {
          entry["attachments"] = item.attachments;
        }
        items.push_back(std::move(entry));
      }
      inputs[name] = std::move(items);
    }
    value["inValues"] = std::move(inputs);
  }
  return value;
}

SessionNode SessionNode::from_json(const nlohmann::json& value) {
  SessionNode node;
  node.sessionId = string_field(value, "sessionId");
  if (node.sessionId.empty()) {
    node.sessionId = string_field(value, "id");
  }
  node.parentSessionId = string_field(value, "parentSessionId");
  if (value.is_object() && value.contains("projectId") &&
      value.at("projectId").is_string()) {
    node.projectId = value.at("projectId").get<std::string>();
  }
  node.purpose = string_field(value, "purpose");
  if (value.is_object() && value.contains("scope") &&
      value.at("scope").is_array()) {
    for (const auto& item : value.at("scope")) {
      if (item.is_string()) {
        node.scope.push_back(item.get<std::string>());
      }
    }
  }
  if (!string_field(value, "addedBy").empty()) {
    node.addedBy = string_field(value, "addedBy");
  }
  if (value.is_object() && value.contains("pinned") &&
      value.at("pinned").is_boolean()) {
    node.pinned = value.at("pinned").get<bool>();
  }
  if (value.is_object() && value.contains("pinOrder") &&
      value.at("pinOrder").is_number()) {
    node.pinOrder = value.at("pinOrder").get<int>();
  }
  if (!string_field(value, "status").empty()) {
    node.status = string_field(value, "status");
  }
  if (value.is_object() && value.contains("lastSeenOutputVersion") &&
      value.at("lastSeenOutputVersion").is_number()) {
    node.lastSeenOutputVersion =
        value.at("lastSeenOutputVersion").get<int>();
  }
  if (value.is_object() && value.contains("outputVersion") &&
      value.at("outputVersion").is_number()) {
    node.outputVersion = value.at("outputVersion").get<int>();
  }
  if (value.is_object() && value.contains("attention") &&
      value.at("attention").is_boolean()) {
    node.attention = value.at("attention").get<bool>();
  }
  if (value.is_object() && value.contains("layoutX") &&
      value.at("layoutX").is_number()) {
    const double x = value.at("layoutX").get<double>();
    if (std::isfinite(x)) {
      node.layoutX = x;
    }
  }
  if (value.is_object() && value.contains("layoutY") &&
      value.at("layoutY").is_number()) {
    const double y = value.at("layoutY").get<double>();
    if (std::isfinite(y)) {
      node.layoutY = y;
    }
  }
  node.updatedAt = string_field(value, "updatedAt");
  if (value.is_object() && value.contains("ports") &&
      value.at("ports").is_object()) {
    const auto& ports = value.at("ports");
    if (ports.contains("in") && ports.at("in").is_array()) {
      for (const auto& item : ports.at("in")) {
        node.inPorts.push_back(PortDefinition::from_json(item));
      }
    }
    if (ports.contains("out") && ports.at("out").is_array()) {
      for (const auto& item : ports.at("out")) {
        node.outPorts.push_back(PortDefinition::from_json(item));
      }
    }
  }
  if (value.is_object() && value.contains("outValues") &&
      value.at("outValues").is_object()) {
    for (const auto& [name, item] : value.at("outValues").items()) {
      PortValue port_value;
      if (item.is_object()) {
        port_value.version = item.value("version", 0);
        port_value.value = item.value("value", nlohmann::json());
        port_value.updatedAt = string_field(item, "updatedAt");
      } else {
        port_value.value = item;
      }
      node.outValues[name] = std::move(port_value);
    }
  }
  if (value.is_object() && value.contains("inValues") &&
      value.at("inValues").is_object()) {
    for (const auto& [name, items] : value.at("inValues").items()) {
      if (!items.is_array()) {
        continue;
      }
      for (const auto& item : items) {
        ReceivedInput input;
        input.fromSession = string_field(item, "fromSession");
        input.port = string_field(item, "port");
        if (item.is_object() && item.contains("version") &&
            item.at("version").is_number()) {
          input.version = item.at("version").get<int>();
        }
        input.value = item.is_object() ? item.value("value", nlohmann::json())
                                       : item;
        input.at = string_field(item, "at");
        if (item.is_object() && item.contains("attachments") &&
            item.at("attachments").is_array()) {
          for (const auto& attachment : item.at("attachments")) {
            if (attachment.is_string()) {
              input.attachments.push_back(attachment.get<std::string>());
            }
          }
        }
        node.inValues[name].push_back(std::move(input));
      }
    }
  }
  return node;
}

nlohmann::json GraphEdge::to_json() const {
  nlohmann::json from;
  if (!fromPort.empty()) {
    from = fromSession + ".out." + strip_direction(fromPort);
  } else if (!select.empty()) {
    from = {{"session", fromSession}, {"select", select}};
  } else {
    from = fromSession + ".out.summary";
  }
  nlohmann::json value = {
      {"from", from},
      {"to", toSession + ".in." + strip_direction(toPort)},
      {"when", when},
  };
  return value;
}

GraphEdge GraphEdge::from_json(const nlohmann::json& value) {
  GraphEdge edge;
  if (!value.is_object()) {
    return edge;
  }
  if (value.contains("from")) {
    const auto endpoint = parse_edge_endpoint(value.at("from"));
    if (endpoint.has_value()) {
      edge.fromSession = endpoint->session;
      edge.fromPort = endpoint->port;
      edge.select = endpoint->select;
    }
  }
  if (value.contains("to")) {
    const auto endpoint = parse_edge_endpoint(value.at("to"));
    if (endpoint.has_value()) {
      edge.toSession = endpoint->session;
      edge.toPort = endpoint->port;
    }
  }
  if (edge.fromPort.empty() && edge.select.empty()) {
    edge.fromPort = "summary";
  }
  if (edge.toPort.empty()) {
    edge.toPort = "instructions";
  }
  if (value.contains("when") && value.at("when").is_string()) {
    edge.when = value.at("when").get<std::string>();
  }
  return edge;
}

std::string GraphEdge::from_label() const {
  if (!fromPort.empty()) {
    return fromSession + ".out." + strip_direction(fromPort);
  }
  if (!select.empty()) {
    std::ostringstream out;
    out << fromSession << ".out.{";
    for (std::size_t i = 0; i < select.size(); ++i) {
      if (i > 0) out << ",";
      out << select[i];
    }
    out << "}";
    return out.str();
  }
  return fromSession + ".out.summary";
}

std::string GraphEdge::to_label() const {
  return toSession + ".in." + strip_direction(toPort);
}

std::optional<EdgeEndpoint> parse_edge_endpoint(const nlohmann::json& value) {
  EdgeEndpoint endpoint;
  if (value.is_string()) {
    const std::string text = normalize_slashes(value.get<std::string>());
    const std::size_t first = text.find('.');
    if (first == std::string::npos) {
      endpoint.session = text;
      endpoint.direction = "out";
      endpoint.port = "summary";
      return endpoint;
    }
    endpoint.session = text.substr(0, first);
    const std::size_t second = text.find('.', first + 1);
    if (second == std::string::npos) {
      endpoint.direction = text.substr(first + 1);
      endpoint.port = endpoint.direction == "in" ? "instructions" : "summary";
      return endpoint;
    }
    endpoint.direction = text.substr(first + 1, second - first - 1);
    endpoint.port = text.substr(second + 1);
    return endpoint;
  }
  if (value.is_object()) {
    endpoint.session = string_field(value, "session");
    endpoint.direction = "out";
    if (value.contains("select") && value.at("select").is_array()) {
      for (const auto& item : value.at("select")) {
        if (item.is_string()) {
          endpoint.select.push_back(item.get<std::string>());
        }
      }
    }
    if (value.contains("port") && value.at("port").is_string()) {
      endpoint.port = value.at("port").get<std::string>();
    }
    if (endpoint.session.empty()) {
      return std::nullopt;
    }
    return endpoint;
  }
  return std::nullopt;
}

nlohmann::json edge_endpoint_to_json(const std::string& session,
                                     const std::string& direction,
                                     const std::string& port,
                                     const std::vector<std::string>& select) {
  if (!select.empty()) {
    return {{"session", session}, {"select", select}};
  }
  return session + "." + direction + "." + strip_direction(port);
}

WorkspaceGraph::WorkspaceGraph(std::filesystem::path data_dir,
                               std::filesystem::path workspace)
    : data_dir_(std::move(data_dir)), workspace_(std::move(workspace)) {}

std::filesystem::path WorkspaceGraph::path() const {
  return data_dir_ / "graph.json";
}

bool WorkspaceGraph::load(std::string* error) {
  nodes_.clear();
  edges_.clear();
  loaded_ = true;
  std::error_code code;
  if (data_dir_.empty() || !std::filesystem::is_regular_file(path(), code)) {
    return true;
  }
  nlohmann::json document;
  if (!read_json(path(), &document, error)) {
    return false;
  }
  if (document.is_object() && document.contains("nodes") &&
      document.at("nodes").is_array()) {
    for (const auto& item : document.at("nodes")) {
      SessionNode node = SessionNode::from_json(item);
      if (!node.sessionId.empty()) {
        nodes_[node.sessionId] = std::move(node);
      }
    }
  }
  if (document.is_object() && document.contains("edges") &&
      document.at("edges").is_array()) {
    for (const auto& item : document.at("edges")) {
      GraphEdge edge = GraphEdge::from_json(item);
      if (!edge.fromSession.empty() && !edge.toSession.empty()) {
        edges_.push_back(std::move(edge));
      }
    }
  }
  recompute_broken_edges();
  return true;
}

bool WorkspaceGraph::save(std::string* error) const {
  if (data_dir_.empty()) {
    return true;
  }
  nlohmann::json nodes = nlohmann::json::array();
  for (const auto& [id, node] : nodes_) {
    (void)id;
    nodes.push_back(node.to_json());
  }
  nlohmann::json edges = nlohmann::json::array();
  for (const auto& edge : edges_) {
    edges.push_back(edge.to_json());
  }
  return write_json(path(), {{"nodes", nodes}, {"edges", edges}}, error);
}

SessionNode* WorkspaceGraph::find(const std::string& session_id) {
  const auto it = nodes_.find(session_id);
  return it == nodes_.end() ? nullptr : &it->second;
}

const SessionNode* WorkspaceGraph::find(const std::string& session_id) const {
  const auto it = nodes_.find(session_id);
  return it == nodes_.end() ? nullptr : &it->second;
}

SessionNode& WorkspaceGraph::upsert(const SessionNode& node) {
  auto [it, inserted] = nodes_.try_emplace(node.sessionId, node);
  if (!inserted) {
    SessionNode& existing = it->second;
    existing.parentSessionId = node.parentSessionId;
    existing.projectId = node.projectId;
    if (!node.purpose.empty()) {
      existing.purpose = node.purpose;
    }
    if (!node.scope.empty()) {
      existing.scope = node.scope;
    }
    if (!node.addedBy.empty() && node.addedBy != "user") {
      existing.addedBy = node.addedBy;
    }
    if (!node.inPorts.empty()) {
      existing.inPorts = node.inPorts;
    }
    if (!node.outPorts.empty()) {
      existing.outPorts = node.outPorts;
    }
    if (node.layoutX.has_value()) {
      existing.layoutX = node.layoutX;
    }
    if (node.layoutY.has_value()) {
      existing.layoutY = node.layoutY;
    }
    existing.updatedAt = node.updatedAt.empty() ? existing.updatedAt
                                                : node.updatedAt;
  }
  return it->second;
}

bool WorkspaceGraph::remove(const std::string& session_id) {
  const bool removed = nodes_.erase(session_id) > 0;
  edges_.erase(std::remove_if(edges_.begin(), edges_.end(),
                             [&](const GraphEdge& edge) {
                               return edge.fromSession == session_id ||
                                      edge.toSession == session_id;
                             }),
               edges_.end());
  return removed;
}

std::string WorkspaceGraph::project_of(const std::string& session_id) const {
  const SessionNode* node = find(session_id);
  std::set<std::string> seen;
  while (node != nullptr && seen.insert(node->sessionId).second) {
    if (node->parentSessionId.empty()) {
      return node->projectId;
    }
    node = find(node->parentSessionId);
  }
  return {};
}

std::vector<std::string> WorkspaceGraph::children(
    const std::string& parent_id) const {
  std::vector<std::string> result;
  for (const auto& [id, node] : nodes_) {
    if (node.parentSessionId == parent_id) {
      result.push_back(id);
    }
  }
  return result;
}

std::vector<std::string> WorkspaceGraph::descendants(
    const std::string& session_id) const {
  std::vector<std::string> result;
  std::vector<std::string> stack = children(session_id);
  std::set<std::string> seen;
  while (!stack.empty()) {
    std::string current = stack.back();
    stack.pop_back();
    if (!seen.insert(current).second) {
      continue;
    }
    result.push_back(current);
    for (const auto& child : children(current)) {
      stack.push_back(child);
    }
  }
  return result;
}

std::vector<std::string> WorkspaceGraph::roots() const {
  std::vector<std::string> result;
  for (const auto& [id, node] : nodes_) {
    if (node.parentSessionId.empty()) {
      result.push_back(id);
    }
  }
  return result;
}

std::vector<std::string> WorkspaceGraph::in_project(
    const std::string& project_id) const {
  std::vector<std::string> result;
  for (const auto& id : roots()) {
    if (project_of(id) == project_id) {
      result.push_back(id);
    }
  }
  return result;
}

bool WorkspaceGraph::is_descendant(const std::string& ancestor,
                                   const std::string& session_id) const {
  if (ancestor.empty() || session_id.empty() || ancestor == session_id) {
    return false;
  }
  const SessionNode* node = find(session_id);
  std::set<std::string> seen;
  while (node != nullptr && !node->parentSessionId.empty() &&
         seen.insert(node->sessionId).second) {
    if (node->parentSessionId == ancestor) {
      return true;
    }
    node = find(node->parentSessionId);
  }
  return false;
}

bool WorkspaceGraph::set_project(const std::string& session_id,
                                 const std::string& project_id,
                                 std::string* error) {
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    if (error != nullptr) {
      *error = "session not found in graph: " + session_id;
    }
    return false;
  }
  if (node->projectId != project_id) {
    node->layoutX.reset();
    node->layoutY.reset();
  }
  node->projectId = project_id;
  node->updatedAt = session::iso8601_now();
  return true;
}

bool WorkspaceGraph::set_parent(const std::string& session_id,
                                const std::string& parent_id,
                                std::string* error) {
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    if (error != nullptr) {
      *error = "session not found in graph: " + session_id;
    }
    return false;
  }
  if (parent_id == session_id) {
    if (error != nullptr) {
      *error = "a session cannot be its own parent";
    }
    return false;
  }
  if (!parent_id.empty()) {
    if (find(parent_id) == nullptr) {
      if (error != nullptr) {
        *error = "parent session not found in graph: " + parent_id;
      }
      return false;
    }
    if (is_descendant(session_id, parent_id)) {
      if (error != nullptr) {
        *error = "cannot move a session below its own descendant";
      }
      return false;
    }
  }
  if (node->parentSessionId != parent_id) {
    node->layoutX.reset();
    node->layoutY.reset();
  }
  node->parentSessionId = parent_id;
  if (!parent_id.empty()) {
    node->projectId.clear();
  }
  node->updatedAt = session::iso8601_now();
  return true;
}

bool WorkspaceGraph::set_layout(const std::string& session_id,
                                std::optional<double> layout_x,
                                std::optional<double> layout_y,
                                std::string* error) {
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    if (error != nullptr) {
      *error = "session not found in graph: " + session_id;
    }
    return false;
  }
  if (layout_x.has_value() != layout_y.has_value()) {
    if (error != nullptr) {
      *error = "layoutX and layoutY must both be set or both be cleared";
    }
    return false;
  }
  if (layout_x.has_value()) {
    if (!std::isfinite(*layout_x) || !std::isfinite(*layout_y)) {
      if (error != nullptr) {
        *error = "layoutX and layoutY must be finite numbers";
      }
      return false;
    }
    node->layoutX = *layout_x;
    node->layoutY = *layout_y;
  } else {
    node->layoutX.reset();
    node->layoutY.reset();
  }
  node->updatedAt = session::iso8601_now();
  return true;
}

std::vector<std::string> WorkspaceGraph::clear_layouts(
    const std::string& project_id) {
  std::vector<std::string> cleared;
  const std::string now = session::iso8601_now();
  for (auto& [id, node] : nodes_) {
    if (!project_id.empty() && project_of(id) != project_id) {
      continue;
    }
    if (node.layoutX.has_value() || node.layoutY.has_value()) {
      node.layoutX.reset();
      node.layoutY.reset();
      node.updatedAt = now;
      cleared.push_back(id);
    }
  }
  return cleared;
}

std::string WorkspaceGraph::normalize_port_name(std::string name) const {
  return strip_direction(name);
}

std::optional<PortDefinition> WorkspaceGraph::resolve_port(
    const SessionNode& node, bool output, const std::string& name) const {
  const std::string normalized = normalize_port_name(name);
  const auto& ports = output ? node.outPorts : node.inPorts;
  for (const auto& port : ports) {
    if (normalize_port_name(port.name) == normalized) {
      return port;
    }
  }
  const std::string full = (output ? "out." : "in.") + normalized;
  return find_builtin_port(full);
}

std::optional<PortDefinition> WorkspaceGraph::output_port(
    const std::string& session_id, const std::string& name) const {
  const SessionNode* node = find(session_id);
  if (node == nullptr) {
    return std::nullopt;
  }
  return resolve_port(*node, true, name);
}

std::optional<PortDefinition> WorkspaceGraph::input_port(
    const std::string& session_id, const std::string& name) const {
  const SessionNode* node = find(session_id);
  if (node == nullptr) {
    return std::nullopt;
  }
  return resolve_port(*node, false, name);
}

bool WorkspaceGraph::edge_reaches(const std::string& from,
                                  const std::string& to) const {
  if (from == to) {
    return true;
  }
  std::set<std::string> visited;
  std::function<bool(const std::string&)> visit = [&](const std::string& current) {
    if (current == to) {
      return true;
    }
    if (!visited.insert(current).second) {
      return false;
    }
    for (const auto& edge : edges_) {
      if (edge.fromSession == current && visit(edge.toSession)) {
        return true;
      }
    }
    return false;
  };
  return visit(from);
}

bool WorkspaceGraph::connect(GraphEdge edge, std::string* error,
                             std::string* warning) {
  if (edge.fromSession.empty() || edge.toSession.empty()) {
    if (error != nullptr) {
      *error = "connect requires source and target sessions";
    }
    return false;
  }
  if (edge.fromSession == edge.toSession) {
    if (error != nullptr) {
      *error = "cannot connect a session to itself";
    }
    return false;
  }
  SessionNode* from_node = find(edge.fromSession);
  if (from_node == nullptr) {
    if (error != nullptr) {
      *error = "source session not found in graph: " + edge.fromSession;
    }
    return false;
  }
  SessionNode* to_node = find(edge.toSession);
  if (to_node == nullptr) {
    if (error != nullptr) {
      *error = "target session not found in graph: " + edge.toSession;
    }
    return false;
  }
  if (edge.fromPort.empty() && edge.select.empty()) {
    edge.fromPort = "summary";
  }
  if (edge.toPort.empty()) {
    edge.toPort = "instructions";
  }
  const std::vector<std::string> source_ports =
      edge.select.empty() ? std::vector<std::string>{edge.fromPort}
                          : edge.select;
  for (const auto& port_name : source_ports) {
    const auto from_port = resolve_port(*from_node, true, port_name);
    if (!from_port.has_value()) {
      if (error != nullptr) {
        *error = "unknown output port: " + edge.fromSession + ".out." + port_name;
      }
      return false;
    }
    const auto to_port = resolve_port(*to_node, false, edge.toPort);
    if (!to_port.has_value()) {
      if (error != nullptr) {
        *error = "unknown input port: " + edge.toSession + ".in." + edge.toPort;
      }
      return false;
    }
    const ConnectCheck check = check_port_connection(*from_port, *to_port);
    if (!check.ok) {
      if (error != nullptr) {
        *error = check.error;
      }
      return false;
    }
    if (warning != nullptr && warning->empty()) {
      *warning = check.warning;
    }
  }
  if (edge_reaches(edge.toSession, edge.fromSession)) {
    if (error != nullptr) {
      *error = "connection would create a cycle: " + edge.fromSession + " -> " +
               edge.toSession;
    }
    return false;
  }
  for (auto& existing : edges_) {
    if (existing.fromSession == edge.fromSession &&
        existing.toSession == edge.toSession &&
        strip_direction(existing.toPort) == strip_direction(edge.toPort) &&
        strip_direction(existing.fromPort) == strip_direction(edge.fromPort) &&
        existing.select == edge.select) {
      existing.when = edge.when;
      return true;
    }
  }
  edges_.push_back(std::move(edge));
  return true;
}

bool WorkspaceGraph::disconnect(const std::string& from_session,
                                const std::string& from_port,
                                const std::string& to_session,
                                const std::string& to_port) {
  const std::size_t before = edges_.size();
  const std::string from = strip_direction(from_port);
  const std::string to = strip_direction(to_port);
  edges_.erase(std::remove_if(edges_.begin(), edges_.end(),
                             [&](const GraphEdge& edge) {
                               const bool from_match =
                                   edge.fromSession == from_session &&
                                   (from.empty() ||
                                    strip_direction(edge.fromPort) == from);
                               const bool to_match =
                                   edge.toSession == to_session &&
                                   (to.empty() ||
                                    strip_direction(edge.toPort) == to);
                               return from_match && to_match;
                             }),
               edges_.end());
  return edges_.size() != before;
}

void WorkspaceGraph::recompute_broken_edges() {
  for (auto& edge : edges_) {
    edge.broken = false;
    edge.brokenReason.clear();
    const SessionNode* from_node = find(edge.fromSession);
    const SessionNode* to_node = find(edge.toSession);
    if (from_node == nullptr || to_node == nullptr) {
      edge.broken = true;
      edge.brokenReason = "session missing";
      continue;
    }
    const auto to_port = resolve_port(*to_node, false, edge.toPort);
    if (!to_port.has_value()) {
      edge.broken = true;
      edge.brokenReason = "input port no longer exists: " + edge.toPort;
      continue;
    }
    const std::vector<std::string> source_ports =
        edge.select.empty() ? std::vector<std::string>{edge.fromPort}
                            : edge.select;
    for (const auto& port_name : source_ports) {
      const auto from_port = resolve_port(*from_node, true, port_name);
      if (!from_port.has_value()) {
        edge.broken = true;
        edge.brokenReason = "output port no longer exists: " + port_name;
        break;
      }
      const ConnectCheck check = check_port_connection(*from_port, *to_port);
      if (!check.ok) {
        edge.broken = true;
        edge.brokenReason = check.error;
        break;
      }
    }
  }
}

bool WorkspaceGraph::when_matches(const GraphEdge& edge,
                                  const std::string& port,
                                  const PortValue& value,
                                  const SessionNode& target) const {
  (void)port;
  (void)target;
  if (edge.when.empty() || edge.when == "every_publish" ||
      edge.when == "first_publish") {
    // `first_publish` is the legacy name for `every_publish`: the first
    // delivery carries the full value, later versions become diff
    // notifications, which the delivery code decides from the target state.
    return true;
  }
  if (edge.when.rfind("decision:", 0) == 0) {
    return decision_has_key(value.value, edge.when.substr(9));
  }
  if (edge.when.rfind("artifact:", 0) == 0) {
    const std::string pattern = edge.when.substr(9);
    for (const auto& path : artifact_paths(value.value)) {
      if (glob_matches(pattern, normalize_slashes(path))) {
        return true;
      }
    }
    return false;
  }
  if (edge.when == "manual") {
    return true;
  }
  return false;
}

nlohmann::json WorkspaceGraph::compute_diff(
    const nlohmann::json& old_value, const nlohmann::json& new_value) const {
  nlohmann::json diff = nlohmann::json::object();
  if (old_value.is_object() && new_value.is_object()) {
    nlohmann::json changed = nlohmann::json::object();
    nlohmann::json added = nlohmann::json::object();
    for (const auto& [key, value] : new_value.items()) {
      if (!old_value.contains(key)) {
        added[key] = value;
      } else if (old_value.at(key) != value) {
        changed[key] = value;
      }
    }
    std::vector<std::string> removed;
    for (const auto& [key, value] : old_value.items()) {
      (void)value;
      if (!new_value.contains(key)) {
        removed.push_back(key);
      }
    }
    if (!added.empty()) diff["added"] = std::move(added);
    if (!changed.empty()) diff["changed"] = std::move(changed);
    if (!removed.empty()) diff["removed"] = removed;
    return diff;
  }
  if (old_value.is_array() && new_value.is_array()) {
    nlohmann::json added = nlohmann::json::array();
    for (const auto& item : new_value) {
      if (std::find(old_value.begin(), old_value.end(), item) ==
          old_value.end()) {
        added.push_back(item);
      }
    }
    if (!added.empty()) diff["added"] = std::move(added);
    return diff;
  }
  diff["old"] = old_value;
  diff["new"] = new_value;
  return diff;
}

PublishOutcome WorkspaceGraph::publish(
    const std::string& session_id,
    const std::map<std::string, nlohmann::json>& ports,
    const std::vector<std::string>& attachments) {
  PublishOutcome outcome;
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    outcome.ok = false;
    outcome.error_class = "session_not_found";
    outcome.error = "session not found in graph: " + session_id;
    return outcome;
  }

  std::vector<std::pair<std::string, PortValue>> updated;
  std::map<std::string, nlohmann::json> effective_ports = ports;
  // Artifact ports with a glob are filled by the harness after worker output
  // (design §6.0.3 (3)): any matching file becomes a new port version without
  // spending an LLM turn.
  if (!workspace_.empty()) {
    std::error_code code;
    if (std::filesystem::is_directory(workspace_, code)) {
      for (const auto& port : node->outPorts) {
        if (port.kind != "artifact" || port.glob.empty()) {
          continue;
        }
        const std::string name = normalize_port_name(port.name);
        if (effective_ports.count(name) > 0) {
          continue;
        }
        std::vector<std::string> matches;
        for (const auto& item :
             std::filesystem::recursive_directory_iterator(workspace_, code)) {
          if (code) {
            break;
          }
          if (!item.is_regular_file(code)) {
            continue;
          }
          std::error_code relative_code;
          std::string relative = std::filesystem::relative(
                                     item.path(), workspace_, relative_code)
                                     .generic_string();
          if (relative_code) {
            continue;
          }
          if (glob_matches(port.glob, relative)) {
            matches.push_back(std::move(relative));
          }
        }
        std::sort(matches.begin(), matches.end());
        if (!matches.empty()) {
          effective_ports[name] = matches;
        }
      }
    }
  }

  if (effective_ports.empty()) {
    outcome.ok = false;
    outcome.error_class = "invalid_arguments";
    outcome.error = "publish_output requires at least one port value";
    return outcome;
  }

  for (const auto& [raw_name, raw_value] : effective_ports) {
    const std::string name = normalize_port_name(raw_name);
    const auto port = resolve_port(*node, true, name);
    if (!port.has_value()) {
      outcome.ok = false;
      outcome.error_class = "unknown_port";
      outcome.error = "unknown output port: " + raw_name;
      outcome.next_actions.push_back("define the port with session_manage ports");
      continue;
    }
    const PortValidation validation =
        validate_port_value(*port, raw_value, workspace_);
    if (!validation.ok) {
      outcome.ok = false;
      const int failures = ++node->portFailures[name];
      if (failures <= 2) {
        outcome.reprompt = true;
        if (outcome.error_class.empty()) {
          outcome.error_class = "port_validation_failed";
        }
        outcome.error =
            "port '" + name + "' was rejected: " + validation.error;
        outcome.next_actions.push_back(
            "fix port '" + name + "' and publish again (attempt " +
            std::to_string(failures) + "/2)");
      } else {
        outcome.escalatedPorts.push_back(name);
        node->attention = true;
        outcome.error_class = "port_escalated";
        outcome.error = "port '" + name +
                        "' failed validation three times; escalated to the "
                        "user (other ports were kept)";
        outcome.next_actions.push_back("wait for the user to fix port " + name);
      }
      continue;
    }
    node->portFailures[name] = 0;
    PortValue& stored = node->outValues[name];
    if (stored.version > 0 && stored.value == validation.normalized) {
      outcome.portVersions[name] = stored.version;
      continue;
    }
    stored.version += 1;
    stored.value = validation.normalized;
    stored.updatedAt = session::iso8601_now();
    updated.emplace_back(name, stored);
    outcome.portVersions[name] = stored.version;
  }

  if (!updated.empty()) {
    outcome.updated = true;
    node->outputVersion += 1;
    node->status = "active";
    if (outcome.escalatedPorts.empty()) {
      node->attention = false;
    }
    node->updatedAt = session::iso8601_now();
  }
  outcome.outputVersion = node->outputVersion;

  auto deliver = [&](const std::string& from_session, const std::string& from_port,
                     const std::string& to_session, const std::string& to_port_name,
                     const std::string& when, const PortValue& source_value,
                     GraphEdge* edge) {
    SessionNode* target = find(to_session);
    if (target == nullptr) {
      if (edge != nullptr) {
        edge->broken = true;
        edge->brokenReason = "target session missing";
      }
      return;
    }
    const auto from_def = resolve_port(*node, true, from_port);
    const auto to_def = resolve_port(*target, false, to_port_name);
    if (!from_def.has_value() || !to_def.has_value()) {
      if (edge != nullptr) {
        edge->broken = true;
        edge->brokenReason = "port missing";
      }
      return;
    }
    const auto converted =
        convert_port_value(*from_def, *to_def, source_value.value);
    if (!converted.has_value()) {
      if (edge != nullptr) {
        edge->broken = true;
        edge->brokenReason = "incompatible port kinds";
      }
      return;
    }
    auto& received = target->inValues[normalize_port_name(to_def->name)];
    int prior_version = 0;
    nlohmann::json prior_value;
    for (const auto& item : received) {
      if (item.fromSession == from_session && item.port == from_port &&
          item.version >= prior_version) {
        prior_version = item.version;
        prior_value = item.value;
      }
    }
    if (prior_version >= source_value.version) {
      return;
    }
    Delivery delivery;
    delivery.fromSession = from_session;
    delivery.fromPort = from_port;
    delivery.toSession = to_session;
    delivery.toPort = strip_direction(to_def->name);
    delivery.when = when;
    delivery.version = source_value.version;
    delivery.diff = prior_version > 0;
    delivery.value = *converted;
    delivery.attachments = attachments;
    if (delivery.diff) {
      const nlohmann::json diff = compute_diff(prior_value, *converted);
      delivery.content =
          "[session_input update from=" + from_session + " port=" + from_port +
          " version=" + std::to_string(source_value.version) +
          "] only the changed parts are shown:\n" + diff.dump(2);
    } else {
      delivery.content = render_port_injection(
          *to_def, *converted, from_session, source_value.version);
    }
    ReceivedInput input;
    input.fromSession = from_session;
    input.port = from_port;
    input.version = source_value.version;
    input.value = *converted;
    input.at = session::iso8601_now();
    input.attachments = attachments;
    if (to_def->accept == "many") {
      received.erase(std::remove_if(received.begin(), received.end(),
                                    [&](const ReceivedInput& item) {
                                      return item.fromSession == from_session &&
                                             item.port == from_port;
                                    }),
                     received.end());
      received.push_back(std::move(input));
    } else {
      received.clear();
      received.push_back(std::move(input));
    }
    delivery.wake = required_satisfied(to_session);
    outcome.deliveries.push_back(std::move(delivery));
  };

  for (auto& edge : edges_) {
    if (edge.fromSession != session_id) {
      continue;
    }
    const SessionNode* target = find(edge.toSession);
    if (target == nullptr) {
      edge.broken = true;
      edge.brokenReason = "target session missing";
      continue;
    }
    std::vector<std::string> candidates;
    if (!edge.select.empty()) {
      candidates = edge.select;
    } else if (!edge.fromPort.empty()) {
      candidates.push_back(strip_direction(edge.fromPort));
    } else {
      for (const auto& [name, value] : updated) {
        (void)value;
        candidates.push_back(name);
      }
    }
    for (const auto& port_name : candidates) {
      const auto stored = node->outValues.find(normalize_port_name(port_name));
      if (stored == node->outValues.end()) {
        continue;
      }
      if (!when_matches(edge, port_name, stored->second, *target)) {
        continue;
      }
      deliver(edge.fromSession, port_name, edge.toSession, edge.toPort,
              edge.when, stored->second, &edge);
    }
  }

  // Implicit upward connection: child out.summary / out.openIssues ->
  // parent in.children (design §6.0.4).
  if (!node->parentSessionId.empty()) {
    for (const auto& [name, value] : updated) {
      if (name != "summary" && name != "openIssues") {
        continue;
      }
      deliver(session_id, name, node->parentSessionId, "children", "implicit",
              value, nullptr);
    }
  }

  return outcome;
}

bool WorkspaceGraph::set_input(const std::string& session_id,
                               const std::string& port_name,
                               const nlohmann::json& value,
                               const std::string& from, std::string* error,
                               const std::vector<std::string>& attachments) {
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    if (error != nullptr) {
      *error = "session not found in graph: " + session_id;
    }
    return false;
  }
  const auto port = resolve_port(*node, false, port_name);
  if (!port.has_value()) {
    if (error != nullptr) {
      *error = "unknown input port: " + port_name;
    }
    return false;
  }
  const PortValidation validation = validate_port_value(*port, value, workspace_);
  if (!validation.ok) {
    if (error != nullptr) {
      *error = validation.error;
    }
    return false;
  }
  auto& received = node->inValues[normalize_port_name(port->name)];
  ReceivedInput input;
  input.fromSession = from.empty() ? "user" : from;
  input.port = port->name;
  input.version = 0;
  for (const auto& item : received) {
    input.version = std::max(input.version, item.version);
  }
  input.value = validation.normalized;
  input.at = session::iso8601_now();
  input.attachments = attachments;
  if (port->accept == "many") {
    received.push_back(std::move(input));
  } else {
    received.clear();
    received.push_back(std::move(input));
  }
  if (required_satisfied(session_id)) {
    wake(session_id);
  }
  return true;
}

bool WorkspaceGraph::required_satisfied(const std::string& session_id) const {
  return missing_required(session_id).empty();
}

std::vector<std::string> WorkspaceGraph::missing_required(
    const std::string& session_id) const {
  std::vector<std::string> missing;
  const SessionNode* node = find(session_id);
  if (node == nullptr) {
    return missing;
  }
  for (const auto& port : node->inPorts) {
    if (!port.required) {
      continue;
    }
    const auto it = node->inValues.find(normalize_port_name(port.name));
    if (it == node->inValues.end() || it->second.empty()) {
      missing.push_back(port.name);
    }
  }
  return missing;
}

std::string WorkspaceGraph::status_symbol(const std::string& session_id) const {
  const SessionNode* node = find(session_id);
  if (node == nullptr) {
    return {};
  }
  if (node->status == "archived") {
    return {};
  }
  bool child_attention = false;
  bool child_unread = false;
  for (const auto& descendant : descendants(session_id)) {
    const SessionNode* child = find(descendant);
    if (child == nullptr) {
      continue;
    }
    child_attention = child_attention || child->attention;
    child_unread = child_unread || child->unread();
  }
  const auto overlay = [&](const std::string& base) {
    if (child_attention) {
      return base.empty() ? std::string("!") : base + "!";
    }
    if (child_unread) {
      return base.empty() ? std::string("*") : base + "*";
    }
    return base;
  };
  if (node->status == "dormant") {
    return overlay({});
  }
  if (node->attention) {
    return "!";
  }
  if (node->status == "active") {
    return overlay("\u25cf");  // ●
  }
  if (node->unread()) {
    return "*";
  }
  if (node->status == "idle" || node->status == "waiting") {
    return overlay("\u25cb");  // ○
  }
  return overlay("\u25cf");
}

std::string WorkspaceGraph::status_label(const std::string& session_id) const {
  const SessionNode* node = find(session_id);
  if (node == nullptr) {
    return "unknown";
  }
  if (node->status == "archived") {
    return "archived";
  }
  if (node->status == "dormant") {
    return "dormant";
  }
  if (node->attention) {
    return "needs attention";
  }
  if (node->status == "active") {
    return node->unread() ? "running (unread output)" : "running";
  }
  if (node->unread()) {
    return "unread";
  }
  if (node->status == "idle" || node->status == "waiting") {
    return "idle";
  }
  return node->status;
}

bool WorkspaceGraph::mark_seen(const std::string& session_id) {
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    return false;
  }
  node->lastSeenOutputVersion = node->outputVersion;
  return true;
}

bool WorkspaceGraph::set_status(const std::string& session_id,
                                const std::string& status) {
  SessionNode* node = find(session_id);
  if (node == nullptr) {
    return false;
  }
  node->status = status;
  node->updatedAt = session::iso8601_now();
  return true;
}

bool WorkspaceGraph::wake(const std::string& session_id) {
  return set_status(session_id, "active");
}

std::vector<std::string> WorkspaceGraph::ordered_in_project(
    const std::string& project_id) const {
  std::vector<std::string> result = in_project(project_id);
  std::sort(result.begin(), result.end(), [&](const std::string& a,
                                              const std::string& b) {
    const SessionNode* left = find(a);
    const SessionNode* right = find(b);
    if (left == nullptr || right == nullptr) {
      return a < b;
    }
    if (left->pinned != right->pinned) {
      return left->pinned;
    }
    if (left->pinned && left->pinOrder != right->pinOrder) {
      return left->pinOrder < right->pinOrder;
    }
    return left->updatedAt > right->updatedAt;
  });
  return result;
}

std::vector<std::string> WorkspaceGraph::ordered_children(
    const std::string& parent_id) const {
  std::vector<std::string> result = children(parent_id);
  std::sort(result.begin(), result.end(), [&](const std::string& a,
                                              const std::string& b) {
    const SessionNode* left = find(a);
    const SessionNode* right = find(b);
    if (left == nullptr || right == nullptr) {
      return a < b;
    }
    if (left->pinned != right->pinned) {
      return left->pinned;
    }
    if (left->pinned && left->pinOrder != right->pinOrder) {
      return left->pinOrder < right->pinOrder;
    }
    return left->updatedAt > right->updatedAt;
  });
  return result;
}

std::vector<std::string> WorkspaceGraph::ordered_roots() const {
  std::vector<std::string> result = roots();
  std::sort(result.begin(), result.end(), [&](const std::string& a,
                                              const std::string& b) {
    const SessionNode* left = find(a);
    const SessionNode* right = find(b);
    if (left == nullptr || right == nullptr) {
      return a < b;
    }
    if (left->pinned != right->pinned) {
      return left->pinned;
    }
    if (left->pinned && left->pinOrder != right->pinOrder) {
      return left->pinOrder < right->pinOrder;
    }
    return left->updatedAt > right->updatedAt;
  });
  return result;
}

}  // namespace kantoku::project
