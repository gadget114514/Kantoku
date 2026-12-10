#include "core/project/plan.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <set>
#include <sstream>

#include "core/project/ports.h"

namespace kantoku::project {
namespace {

std::string trim(std::string value) {
  const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
              value.end());
  return value;
}

PlanValidation failure(std::string error_class, std::string error,
                       std::vector<std::string> next_actions = {}) {
  PlanValidation result;
  result.ok = false;
  result.error_class = std::move(error_class);
  result.error = std::move(error);
  result.next_actions = std::move(next_actions);
  return result;
}

bool parse_index_reference(const std::string& reference,
                           const SessionPlan& plan, int* out) {
  if (reference.empty()) {
    return false;
  }
  std::string text = reference;
  if (!text.empty() && (text[0] == 's' || text[0] == 'S') &&
      text.size() > 1 && std::isdigit(static_cast<unsigned char>(text[1]))) {
    text = text.substr(1);
  }
  if (std::all_of(text.begin(), text.end(),
                  [](unsigned char c) { return std::isdigit(c) != 0; })) {
    try {
      const int index = std::stoi(text);
      if (index >= 0 && index < static_cast<int>(plan.sessions.size())) {
        *out = index;
        return true;
      }
    } catch (const std::exception&) {
    }
  }
  for (std::size_t i = 0; i < plan.sessions.size(); ++i) {
    if (!plan.sessions[i].id.empty() && plan.sessions[i].id == reference) {
      *out = static_cast<int>(i);
      return true;
    }
    if (plan.sessions[i].purpose == reference) {
      *out = static_cast<int>(i);
      return true;
    }
  }
  return false;
}

bool parse_endpoint(const nlohmann::json& value, const SessionPlan& plan,
                    int* index, std::string* port,
                    std::vector<std::string>* select, std::string* error) {
  std::string session_ref;
  if (value.is_string()) {
    const std::string text = value.get<std::string>();
    const std::size_t first = text.find('.');
    if (first == std::string::npos) {
      session_ref = text;
    } else {
      session_ref = text.substr(0, first);
      const std::size_t second = text.find('.', first + 1);
      if (second == std::string::npos) {
        *port = text.substr(first + 1);
      } else {
        *port = text.substr(second + 1);
      }
    }
  } else if (value.is_object()) {
    if (value.contains("session") && value.at("session").is_string()) {
      session_ref = value.at("session").get<std::string>();
    } else if (value.contains("sessionIndex") &&
               value.at("sessionIndex").is_number()) {
      session_ref = std::to_string(value.at("sessionIndex").get<int>());
    }
    if (value.contains("select") && value.at("select").is_array()) {
      for (const auto& item : value.at("select")) {
        if (item.is_string()) {
          select->push_back(item.get<std::string>());
        }
      }
    }
    if (value.contains("port") && value.at("port").is_string()) {
      *port = value.at("port").get<std::string>();
    }
  } else {
    *error = "edge endpoint must be a string or an object";
    return false;
  }
  if (!parse_index_reference(session_ref, plan, index)) {
    *error = "edge endpoint refers to an unknown session: '" + session_ref +
             "'";
    return false;
  }
  return true;
}

PlanValidation validate_ports(const nlohmann::json& ports,
                              const std::string& purpose) {
  if (ports.is_null()) {
    return {};
  }
  if (!ports.is_object()) {
    return failure("invalid_plan",
                   "ports for session '" + purpose + "' must be an object",
                   {"use {\"in\": [...], \"out\": [...]}"});
  }
  for (const char* direction : {"in", "out"}) {
    if (!ports.contains(direction)) {
      continue;
    }
    if (!ports.at(direction).is_array()) {
      return failure("invalid_plan",
                     std::string("ports.") + direction + " must be an array",
                     {"list port objects"});
    }
    for (const auto& item : ports.at(direction)) {
      const PortDefinition port = PortDefinition::from_json(item);
      if (port.name.empty()) {
        return failure("invalid_plan", "a port has no name",
                       {"give every port a name"});
      }
      if (!parse_port_kind(port.kind).has_value()) {
        return failure("invalid_plan",
                       "port '" + port.name + "' has unknown kind '" +
                           port.kind + "'",
                       {"use text, summary, decisions, artifact or json"});
      }
      if (!port.glob.empty() && port.kind != "artifact") {
        return failure("invalid_plan",
                       "port '" + port.name + "' has a glob but is not artifact",
                       {"glob is only valid for artifact ports"});
      }
      if (!port.schema.is_null() && port.kind != "json") {
        return failure("invalid_plan",
                       "port '" + port.name + "' has a schema but is not json",
                       {"schema is only valid for json ports"});
      }
      if (port.accept != "one" && port.accept != "many") {
        return failure("invalid_plan",
                       "port '" + port.name + "' has invalid accept '" +
                           port.accept + "'",
                       {"use one or many"});
      }
      if (port.required && std::string(direction) == "out") {
        return failure("invalid_plan",
                       "output port '" + port.name + "' cannot be required",
                       {"required is only valid for input ports"});
      }
    }
  }
  return {};
}

}  // namespace

PlanValidation parse_session_plan(const nlohmann::json& value,
                                  SessionPlan* out) {
  if (out == nullptr) {
    return failure("invalid_plan", "no output target", {});
  }
  if (!value.is_object()) {
    return failure("invalid_plan", "the plan must be a JSON object",
                   {"return {\"sessions\": [...], \"edges\": [...]}"});
  }
  *out = SessionPlan{};
  if (value.contains("goal") && value.at("goal").is_string()) {
    out->goal = value.at("goal").get<std::string>();
  }
  if (!value.contains("sessions") || !value.at("sessions").is_array()) {
    return failure("invalid_plan", "the plan needs a sessions[] array",
                   {"split the goal into at least one session"});
  }
  for (const auto& item : value.at("sessions")) {
    if (!item.is_object()) {
      return failure("invalid_plan", "every session must be an object",
                     {"use {purpose, scope?, ports?}"});
    }
    PlannedSession planned;
    if (item.contains("id") && item.at("id").is_string()) {
      planned.id = item.at("id").get<std::string>();
    }
    if (item.contains("purpose") && item.at("purpose").is_string()) {
      planned.purpose = trim(item.at("purpose").get<std::string>());
    }
    if (planned.purpose.empty()) {
      return failure("invalid_plan", "every session needs a non-empty purpose",
                     {"write one line describing the session's purpose"});
    }
    if (item.contains("scope")) {
      if (!item.at("scope").is_array()) {
        return failure("invalid_plan",
                       "scope for '" + planned.purpose + "' must be an array",
                       {"use path globs such as src/auth/**"});
      }
      for (const auto& entry : item.at("scope")) {
        if (!entry.is_string() || trim(entry.get<std::string>()).empty()) {
          return failure("invalid_plan", "scope entries must be non-empty strings",
                         {"use path globs such as src/auth/**"});
        }
        planned.scope.push_back(entry.get<std::string>());
      }
    }
    if (item.contains("ports")) {
      const PlanValidation ports = validate_ports(item.at("ports"),
                                                  planned.purpose);
      if (!ports.ok) {
        return ports;
      }
      planned.ports = item.at("ports");
    }
    out->sessions.push_back(std::move(planned));
  }
  if (out->sessions.empty()) {
    return failure("invalid_plan", "the plan contains no sessions",
                   {"create at least one session"});
  }

  // Duplicate scope lists would create two sessions with the same boundary.
  for (std::size_t i = 0; i < out->sessions.size(); ++i) {
    if (out->sessions[i].scope.empty()) {
      continue;
    }
    std::vector<std::string> left = out->sessions[i].scope;
    std::sort(left.begin(), left.end());
    for (std::size_t j = i + 1; j < out->sessions.size(); ++j) {
      std::vector<std::string> right = out->sessions[j].scope;
      std::sort(right.begin(), right.end());
      if (left == right) {
        return failure("invalid_plan",
                       "sessions '" + out->sessions[i].purpose + "' and '" +
                           out->sessions[j].purpose +
                           "' have the same scope",
                       {"give each session a distinct scope"});
      }
    }
  }

  if (value.contains("edges")) {
    if (!value.at("edges").is_array()) {
      return failure("invalid_plan", "edges must be an array", {});
    }
    for (const auto& item : value.at("edges")) {
      if (!item.is_object()) {
        return failure("invalid_plan", "every edge must be an object", {});
      }
      PlannedEdge edge;
      std::string error;
      if (!item.contains("from") ||
          !parse_endpoint(item.at("from"), *out, &edge.fromIndex,
                          &edge.fromPort, &edge.select, &error)) {
        return failure("invalid_plan",
                       error.empty() ? "edge is missing 'from'" : error,
                       {"reference a planned session"});
      }
      if (!item.contains("to") ||
          !parse_endpoint(item.at("to"), *out, &edge.toIndex, &edge.toPort,
                          nullptr, &error)) {
        return failure("invalid_plan",
                       error.empty() ? "edge is missing 'to'" : error,
                       {"reference a planned session"});
      }
      if (edge.fromIndex == edge.toIndex) {
        return failure("invalid_plan", "an edge cannot connect a session to itself",
                       {"connect two different sessions"});
      }
      if (item.contains("when") && item.at("when").is_string()) {
        edge.when = item.at("when").get<std::string>();
      }
      out->edges.push_back(std::move(edge));
    }
  }

  // Cycle detection over the planned edges.
  std::vector<std::vector<int>> adjacency(out->sessions.size());
  for (const auto& edge : out->edges) {
    adjacency[static_cast<std::size_t>(edge.fromIndex)].push_back(edge.toIndex);
  }
  std::vector<int> state(out->sessions.size(), 0);  // 0 unvisited, 1 open, 2 done
  std::function<bool(int)> visit = [&](int node) {
    if (state[static_cast<std::size_t>(node)] == 1) {
      return true;
    }
    if (state[static_cast<std::size_t>(node)] == 2) {
      return false;
    }
    state[static_cast<std::size_t>(node)] = 1;
    for (int next : adjacency[static_cast<std::size_t>(node)]) {
      if (visit(next)) {
        return true;
      }
    }
    state[static_cast<std::size_t>(node)] = 2;
    return false;
  };
  for (std::size_t i = 0; i < out->sessions.size(); ++i) {
    if (visit(static_cast<int>(i))) {
      return failure("invalid_plan", "edges contain a cycle",
                     {"remove the edge that closes the cycle"});
    }
  }
  return {};
}

}  // namespace kantoku::project
