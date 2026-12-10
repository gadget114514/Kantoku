#include "core/exec/sandbox.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "platform/platform.h"

namespace kantoku::exec {
namespace {

std::string lower_ascii(std::string_view input) {
  std::string out(input);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

bool equals_ignore_case(std::string_view a, std::string_view b) {
  return lower_ascii(a) == lower_ascii(b);
}

bool starts_with_ignore_case(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  return equals_ignore_case(text.substr(0, prefix.size()), prefix);
}

std::string join_tokens(const std::vector<std::string>& argv) {
  std::string joined;
  for (const auto& part : argv) {
    if (!joined.empty()) {
      joined.push_back(' ');
    }
    joined += part;
  }
  return joined;
}

bool token_is_dangerous(std::string_view raw_token) {
  std::string token = lower_ascii(raw_token);
  while (!token.empty() && (token.front() == '"' || token.front() == '\'')) {
    token.erase(token.begin());
  }
  while (!token.empty() && (token.back() == '"' || token.back() == '\'')) {
    token.pop_back();
  }

  static const std::vector<std::string> denied = {
      "rm",          "rmdir",       "rd",           "del",
      "erase",       "remove-item", "ri",           "rd /s",
      "format",      "set-content", "out-file",     "add-content",
      "shutdown",    "restart-computer", "reg delete", "takeown",
      "icacls",      "cacls",       "diskpart",     "mkfs",
  };
  for (const auto& rule : denied) {
    if (token == rule) {
      return true;
    }
  }
  return false;
}

bool command_is_build_or_write(const std::string& command) {
  static const std::vector<std::string> destructive = {
      "git commit",    "git reset",     "git checkout", "git clean",
      "git push",      "git pull",      "git restore",  "git rm",
      "npm install",   "npm ci",        "yarn install", "pnpm install",
      "pip install",   "pip3 install",  "uv pip install",
      "cargo install", "cargo add",     "dotnet publish",
      "reg add",       "reg delete",
  };
  for (const auto& fragment : destructive) {
    if (command.find(fragment) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool is_path_like(std::string_view token) {
  std::string cleaned(token);
  while (!cleaned.empty() &&
         (cleaned.front() == '"' || cleaned.front() == '\'')) {
    cleaned.erase(cleaned.begin());
  }
  while (!cleaned.empty() &&
         (cleaned.back() == '"' || cleaned.back() == '\'')) {
    cleaned.pop_back();
  }
  if (cleaned.size() < 2) {
    return false;
  }
  if (cleaned.find("://") != std::string::npos) {
    return false;
  }
  if (cleaned.front() == '-' || cleaned.front() == '/') {
    return false;
  }
  const bool has_separator = cleaned.find('\\') != std::string::npos ||
                             cleaned.find('/') != std::string::npos;
  const bool has_drive =
      cleaned.size() >= 2 &&
      std::isalpha(static_cast<unsigned char>(cleaned[0])) && cleaned[1] == ':';
  const bool unc = cleaned.size() >= 2 && cleaned[0] == '\\' &&
                   cleaned[1] == '\\';
  return has_separator || has_drive || unc;
}

std::string unquote_path_token(std::string_view token) {
  std::string cleaned(token);
  while (!cleaned.empty() &&
         (cleaned.front() == '"' || cleaned.front() == '\'')) {
    cleaned.erase(cleaned.begin());
  }
  while (!cleaned.empty() &&
         (cleaned.back() == '"' || cleaned.back() == '\'')) {
    cleaned.pop_back();
  }
  return cleaned;
}

std::string normalize_for_compare(Path path) {
  std::error_code ec;
  Path absolute = std::filesystem::weakly_canonical(path, ec);
  if (ec) {
    absolute = std::filesystem::absolute(path, ec).lexically_normal();
  }
  std::string text = absolute.generic_string();
  return lower_ascii(text);
}

bool is_within(const Path& root, const Path& candidate) {
  const std::string normalized_root = normalize_for_compare(root);
  const std::string normalized_candidate = normalize_for_compare(candidate);
  if (normalized_root.empty()) {
    return true;
  }
  if (normalized_candidate == normalized_root) {
    return true;
  }
  std::string prefix = normalized_root;
  if (!prefix.empty() && prefix.back() != '/') {
    prefix.push_back('/');
  }
  return normalized_candidate.rfind(prefix, 0) == 0;
}

std::optional<PolicyViolation> check_paths(const SandboxProfile& profile,
                                           const std::string& command) {
  if (profile.workspace_root.empty()) {
    return std::nullopt;
  }

  std::size_t index = 0;
  while (index < command.size()) {
    while (index < command.size() && std::isspace(static_cast<unsigned char>(
                                        command[index]))) {
      ++index;
    }
    std::size_t end = index;
    while (end < command.size() &&
           !std::isspace(static_cast<unsigned char>(command[end]))) {
      ++end;
    }
    if (end > index) {
      const std::string token = command.substr(index, end - index);
      if (is_path_like(token)) {
        const Path candidate = profile.workspace_root /
                               platform::path_from_utf8(
                                   unquote_path_token(token));
        if (!is_within(profile.workspace_root, candidate)) {
          PolicyViolation violation;
          violation.rule = "workspace_path_escape";
          violation.detail = token;
          return violation;
        }
      }
    }
    index = end + 1;
  }
  return std::nullopt;
}

}  // namespace

std::string isolation_level_name(IsolationLevel level) {
  switch (level) {
    case IsolationLevel::HostGuarded:
      return "host-guarded";
    case IsolationLevel::ExternalSandbox:
      return "external-sandbox";
    case IsolationLevel::WorkerNative:
      return "worker-native";
  }
  return "host-guarded";
}

std::optional<IsolationLevel> parse_isolation_level(std::string_view name) {
  const std::string lowered = lower_ascii(name);
  if (lowered == "host-guarded" || lowered == "l0") {
    return IsolationLevel::HostGuarded;
  }
  if (lowered == "external-sandbox" || lowered == "sbx" || lowered == "l1") {
    return IsolationLevel::ExternalSandbox;
  }
  if (lowered == "worker-native" || lowered == "l2") {
    return IsolationLevel::WorkerNative;
  }
  return std::nullopt;
}

SandboxProfile SandboxProfile::host_guarded(Path workspace_root) {
  SandboxProfile profile;
  profile.level = IsolationLevel::HostGuarded;
  profile.workspace_root = std::move(workspace_root);
  profile.allowed_env = default_env_allowlist();
  profile.enforce_rules = true;
  return profile;
}

SandboxProfile SandboxProfile::external_sandbox(Path workspace_root,
                                                std::vector<std::string> prefix,
                                                std::string cli_name) {
  SandboxProfile profile;
  profile.level = IsolationLevel::ExternalSandbox;
  profile.workspace_root = std::move(workspace_root);
  profile.allowed_env = default_env_allowlist();
  profile.command_prefix = std::move(prefix);
  profile.external_cli = std::move(cli_name);
  profile.enforce_rules = false;
  return profile;
}

SandboxProfile SandboxProfile::worker_native(Path workspace_root) {
  SandboxProfile profile;
  profile.level = IsolationLevel::WorkerNative;
  profile.workspace_root = std::move(workspace_root);
  profile.allowed_env = default_env_allowlist();
  profile.enforce_rules = false;
  return profile;
}

std::optional<PolicyViolation> inspect_command(const SandboxProfile& profile,
                                               const ProcessRequest& request) {
  if (!profile.enforce_rules) {
    return std::nullopt;
  }

  const std::string command =
      request.use_shell ? join_tokens(request.argv) : join_tokens(request.argv);
  const std::string lowered = lower_ascii(command);

  if (lowered.find('>') != std::string::npos) {
    PolicyViolation violation;
    violation.rule = "shell_redirection";
    violation.detail = command;
    violation.error_class = "supervisor_boundary_violation";
    return violation;
  }

  std::size_t index = 0;
  while (index < lowered.size()) {
    while (index < lowered.size() &&
           std::isspace(static_cast<unsigned char>(lowered[index]))) {
      ++index;
    }
    std::size_t end = index;
    while (end < lowered.size() &&
           !std::isspace(static_cast<unsigned char>(lowered[end]))) {
      ++end;
    }
    if (end > index) {
      const std::string token = lowered.substr(index, end - index);
      if (token_is_dangerous(token)) {
        PolicyViolation violation;
        violation.rule = "dangerous_command";
        violation.detail = token;
        violation.error_class = "supervisor_boundary_violation";
        return violation;
      }
    }
    index = end + 1;
  }

  if (command_is_build_or_write(lowered)) {
    PolicyViolation violation;
    violation.rule = "long_running_or_write_command";
    violation.detail = command;
    violation.error_class = "supervisor_boundary_violation";
    return violation;
  }

  return check_paths(profile, command);
}

ProcessRequest apply_sandbox(const SandboxProfile& profile,
                             ProcessRequest request) {
  if (!profile.workspace_root.empty()) {
    request.working_directory = profile.workspace_root;
  }

  if (!profile.allowed_env.empty()) {
    request.filter_environment = true;
    request.env_allowlist = profile.allowed_env;
  }
  for (const auto& [name, value] : profile.extra_env) {
    request.env_extra.emplace_back(name, value);
  }

  if (profile.level == IsolationLevel::ExternalSandbox &&
      !profile.command_prefix.empty()) {
    std::vector<std::string> wrapped = profile.command_prefix;
    wrapped.insert(wrapped.end(), request.argv.begin(), request.argv.end());
    request.argv = std::move(wrapped);
  }

  return request;
}

nlohmann::json sandbox_metadata(const SandboxProfile& profile) {
  nlohmann::json metadata;
  metadata["level"] = isolation_level_name(profile.level);
  metadata["workspace"] = profile.workspace_root.generic_string();
  metadata["enforce_rules"] = profile.enforce_rules;
  metadata["external_cli"] =
      profile.external_cli.empty() ? std::string("none") : profile.external_cli;
  metadata["command_prefix"] = profile.command_prefix;
  metadata["env_allowlist"] = profile.allowed_env;
  return metadata;
}

}  // namespace kantoku::exec
