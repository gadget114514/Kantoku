#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::project {

// Structured Session Plan produced by the Supervisor (design §6.0, 6.0.6).
struct PlannedSession {
  std::string id;  // optional reference id
  std::string purpose;
  std::vector<std::string> scope;
  nlohmann::json ports = nlohmann::json::object();
};

struct PlannedEdge {
  int fromIndex = -1;
  std::string fromPort;
  std::vector<std::string> select;
  int toIndex = -1;
  std::string toPort;
  std::string when = "every_publish";
};

struct SessionPlan {
  std::string goal;
  std::vector<PlannedSession> sessions;
  std::vector<PlannedEdge> edges;
};

struct PlanValidation {
  bool ok = true;
  std::string error_class;
  std::string error;
  std::vector<std::string> next_actions;
};

// Strictly parses and validates a plan object:
//   { "goal": "...", "sessions": [{purpose, scope?, ports?}], "edges": [...] }
// Empty purposes, duplicate scopes, unknown edge endpoints and cyclic edges
// are rejected so the harness can re-prompt (design §6.0).
PlanValidation parse_session_plan(const nlohmann::json& value,
                                  SessionPlan* out);

}  // namespace kantoku::project
