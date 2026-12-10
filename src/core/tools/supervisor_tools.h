#pragma once

#include <filesystem>
#include <vector>

#include "core/exec/process.h"
#include "core/recall/recall.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/session_manager.h"
#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"

namespace kantoku::tools {

struct SupervisorToolDeps {
  supervisor::ISupervisorRuntime* runtime = nullptr;
  supervisor::SessionManager* sessions = nullptr;
  recall::RecallService* recall = nullptr;
  exec::IProcessRunner* process_runner = nullptr;
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  int exec_default_timeout_ms = 15000;
  int exec_max_timeout_ms = 30000;
};

std::vector<ToolDefinition> make_supervisor_tools(SupervisorToolDeps deps);
void register_supervisor_tools(ToolRegistry& registry, SupervisorToolDeps deps);

}  // namespace kantoku::tools
