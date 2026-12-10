#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace kantoku::router {

// The task classes the compression strategy router distinguishes.
//   General                 - no specialisation
//   Investigation           - exploration / research driven work
//   ImplementationSupervision - directing workers that edit code
//   IncidentResponse        - debugging an active failure
enum class TaskKind {
  General,
  Investigation,
  ImplementationSupervision,
  IncidentResponse,
};

std::string_view task_kind_name(TaskKind kind);

// Accepts canonical names as well as a handful of aliases and the Japanese
// labels used by the design document (調査 / 実装監督 / 障害対応).
std::optional<TaskKind> task_kind_from_string(std::string_view name);

}  // namespace kantoku::router
