#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/supervisor/types.h"

namespace kantoku::supervisor {

// Strict "one action per turn" protocol (design §3.5/§3.6).
enum class ViolationCode {
  None,
  EmptyResponse,
  MultipleActions,
  InvalidArgumentsJson,
  ArgumentsNotObject,
  UnknownTool,
  ForbiddenTool,
  MissingArgument,
  InvalidArgumentType,
};

std::string_view violation_code_name(ViolationCode code);

struct ProtocolViolation {
  ViolationCode code = ViolationCode::None;
  std::string detail;

  std::string error_class() const;
  bool empty() const { return code == ViolationCode::None; }
};

struct ProtocolSchema {
  std::vector<std::string> allowed_tools = {
      "exec",         "task_manage",   "dispatch",
      "resolve",      "memory",        "session_manage",
  };
  std::vector<std::string> forbidden_tools = {"write", "edit", "patch"};
  std::string dispatch_tool = "dispatch";
  // Supervisor harness dispatch is backend work: a goal/title or taskIds is
  // accepted instead of requiring taskIds.
  bool work_dispatch = false;
};

struct ProtocolParseResult {
  bool ok = false;
  SupervisorAction action;
  ProtocolViolation violation;
};

ProtocolParseResult parse_supervisor_response(
    const SupervisorResponse& response, const ProtocolSchema& schema = {});

// Instruction appended to the next prompt after a violation.
std::string correction_prompt(const ProtocolViolation& violation, int attempt);

}  // namespace kantoku::supervisor
