#include "core/router/task_kind.h"

#include <algorithm>
#include <cctype>

namespace kantoku::router {
namespace {

std::string normalize(std::string_view name) {
  std::string result;
  result.reserve(name.size());
  for (char raw : name) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c == '-' || c == ' ') {
      result.push_back('_');
    } else {
      result.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return result;
}

}  // namespace

std::string_view task_kind_name(TaskKind kind) {
  switch (kind) {
    case TaskKind::General:
      return "general";
    case TaskKind::Investigation:
      return "investigation";
    case TaskKind::ImplementationSupervision:
      return "implementation_supervision";
    case TaskKind::IncidentResponse:
      return "incident_response";
  }
  return "general";
}

std::optional<TaskKind> task_kind_from_string(std::string_view name) {
  const std::string value = normalize(name);
  if (value.empty() || value == "general" || value == "default" ||
      value == "other") {
    return TaskKind::General;
  }
  if (value == "investigation" || value == "research" || value == "explore" ||
      value == "survey" || value == "調査") {
    return TaskKind::Investigation;
  }
  if (value == "implementation_supervision" || value == "implementation" ||
      value == "supervision" || value == "supervise" || value == "coding" ||
      value == "実装監督") {
    return TaskKind::ImplementationSupervision;
  }
  if (value == "incident_response" || value == "incident" ||
      value == "debugging" || value == "triage" || value == "障害対応") {
    return TaskKind::IncidentResponse;
  }
  return std::nullopt;
}

}  // namespace kantoku::router
