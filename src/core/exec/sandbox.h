#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"

namespace kantoku::exec {

enum class IsolationLevel {
  HostGuarded,
  ExternalSandbox,
  WorkerNative,
};

std::string isolation_level_name(IsolationLevel level);
std::optional<IsolationLevel> parse_isolation_level(std::string_view name);

struct SandboxProfile {
  IsolationLevel level = IsolationLevel::HostGuarded;

  Path workspace_root;
  std::vector<std::string> allowed_env;
  std::vector<std::pair<std::string, std::string>> extra_env;

  std::vector<std::string> command_prefix;
  std::string external_cli;

  bool enforce_rules = true;

  static SandboxProfile host_guarded(Path workspace_root);
  static SandboxProfile external_sandbox(Path workspace_root,
                                         std::vector<std::string> prefix,
                                         std::string cli_name = "sbx");
  static SandboxProfile worker_native(Path workspace_root);
};

struct PolicyViolation {
  std::string rule;
  std::string detail;
  std::string error_class = "sandbox_policy_violation";
};

std::optional<PolicyViolation> inspect_command(const SandboxProfile& profile,
                                               const ProcessRequest& request);

ProcessRequest apply_sandbox(const SandboxProfile& profile,
                             ProcessRequest request);

nlohmann::json sandbox_metadata(const SandboxProfile& profile);

}  // namespace kantoku::exec
