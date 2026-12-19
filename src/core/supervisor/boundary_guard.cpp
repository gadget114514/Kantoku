#include "core/supervisor/boundary_guard.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>

#include "core/supervisor/types.h"

namespace kantoku::supervisor {
namespace {

bool is_separator(char c) {
  return c == ';' || c == '\n' || c == '|' || c == '&';
}

// Splits a shell command into pipeline segments, keeping quoted text intact.
std::vector<std::vector<std::string>> split_segments(std::string_view command) {
  std::vector<std::vector<std::string>> segments;
  std::vector<std::string> current;
  std::string token;
  char quote = 0;
  bool escaped = false;

  auto flush_token = [&]() {
    if (!token.empty()) {
      current.push_back(token);
      token.clear();
    }
  };
  auto flush_segment = [&]() {
    flush_token();
    if (!current.empty()) {
      segments.push_back(current);
      current.clear();
    }
  };

  for (std::size_t i = 0; i < command.size(); ++i) {
    const char c = command[i];
    if (escaped) {
      token.push_back(c);
      escaped = false;
      continue;
    }
    if (c == '\\' && quote != '\'') {
      escaped = true;
      continue;
    }
    if (quote != 0) {
      if (c == quote) {
        quote = 0;
      } else {
        token.push_back(c);
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
      continue;
    }
    if (is_separator(c)) {
      flush_segment();
      // Collapse "||" and "&&" and consume the second character.
      if (i + 1 < command.size() && command[i + 1] == c) {
        ++i;
      }
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      flush_token();
      continue;
    }
    token.push_back(c);
  }
  flush_segment();
  return segments;
}

// True when an unquoted redirection or command/process substitution appears.
bool has_redirection(std::string_view command, std::string* reason) {
  char quote = 0;
  bool escaped = false;
  for (std::size_t i = 0; i < command.size(); ++i) {
    const char c = command[i];
    if (escaped) {
      escaped = false;
      continue;
    }
    if (c == '\\' && quote != '\'') {
      escaped = true;
      continue;
    }
    if (quote != 0) {
      if (c == quote) {
        quote = 0;
        continue;
      }
      if (quote == '"') {
        if (c == '`') {
          if (reason != nullptr) {
            *reason = "command substitution is not allowed in supervisor exec";
          }
          return true;
        }
        if (c == '$' && i + 1 < command.size() && command[i + 1] == '(') {
          if (reason != nullptr) {
            *reason = "command substitution is not allowed in supervisor exec";
          }
          return true;
        }
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
      continue;
    }
    if (c == '>') {
      if (i + 1 < command.size() && command[i + 1] == '(') {
        if (reason != nullptr) {
          *reason = "process substitution is not allowed in supervisor exec";
        }
        return true;
      }
      if (reason != nullptr) {
        *reason = "output redirection is not allowed in supervisor exec";
      }
      return true;
    }
    if (c == '<' && i + 1 < command.size() && command[i + 1] == '(') {
      if (reason != nullptr) {
        *reason = "process substitution is not allowed in supervisor exec";
      }
      return true;
    }
    if (c == '`') {
      if (reason != nullptr) {
        *reason = "command substitution is not allowed in supervisor exec";
      }
      return true;
    }
    if (c == '$' && i + 1 < command.size() && command[i + 1] == '(') {
      if (reason != nullptr) {
        *reason = "command substitution is not allowed in supervisor exec";
      }
      return true;
    }
  }
  return false;
}

std::string basename_lower(std::string token) {
  std::replace(token.begin(), token.end(), '\\', '/');
  const std::size_t slash = token.find_last_of('/');
  if (slash != std::string::npos) {
    token = token.substr(slash + 1);
  }
  std::string result;
  result.reserve(token.size());
  for (char c : token) {
    result.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(c))));
  }
  if (result.size() > 4 && result.substr(result.size() - 4) == ".exe") {
    result.resize(result.size() - 4);
  }
  return result;
}

bool in_set(const std::set<std::string>& values, const std::string& value) {
  return values.find(value) != values.end();
}

const std::set<std::string>& destructive_commands() {
  static const std::set<std::string> commands = {
      "rm",     "rmdir",  "del",     "erase",   "rd",      "mkdir",
      "md",     "touch",  "tee",     "truncate", "shred",  "mv",
      "move",   "cp",     "copy",    "xcopy",   "robocopy", "chmod",
      "chown",  "attrib", "icacls",  "takeown", "format",  "diskpart",
      "taskkill", "kill", "killall", "pkill",   "shutdown", "powercfg",
      "reg",    "sc",     "schtasks", "wget",   "curl",    "invoke-webrequest",
      "invoke-restmethod", "iwr",     "set-content", "add-content",
      "clear-content", "out-file", "new-item", "remove-item", "move-item",
      "copy-item", "rename-item", "invoke-expression", "iex", "start-process",
      "start-job", "stop-process", "stop-computer", "restart-computer",
      "docker", "kubectl", "helm", "npm", "pnpm", "yarn", "pip", "pip3",
      "uv",     "cargo",  "go",      "dotnet",  "mvn",     "gradle",
      "gradlew", "make",  "ninja",   "msbuild", "ctest",   "cmake",
      "gcc",    "g++",    "clang",   "clang++", "cl",      "rustc",
      "javac",  "python", "python3", "node",    "perl",    "ruby",
      "php",    "git",    "svn",     "hg",
  };
  return commands;
}

const std::set<std::string>& allowed_git_subcommands() {
  static const std::set<std::string> commands = {
      "status", "log",    "diff",   "show", "blame", "grep",
      "branch", "remote", "tag",    "describe", "rev-parse", "rev-list",
      "ls-files", "ls-tree", "cat-file", "shortlog", "reflog", "config",
      "show-ref", "for-each-ref", "whatchanged",
  };
  return commands;
}

// Inspects one pipeline segment; returns an empty string when allowed.
std::string inspect_segment(const std::vector<std::string>& tokens) {
  if (tokens.empty()) {
    return {};
  }
  std::size_t index = 0;
  // Skip env assignments and harmless wrappers.
  while (index < tokens.size()) {
    const std::string& token = tokens[index];
    const std::size_t equals = token.find('=');
    if (equals != std::string::npos && equals > 0 &&
        token.find_first_of(" \t") == std::string::npos &&
        token[0] != '-' && token[0] != '/') {
      ++index;
      continue;
    }
    if (token == "sudo" || token == "time" || token == "command") {
      ++index;
      continue;
    }
    break;
  }
  if (index >= tokens.size()) {
    return {};
  }

  const std::string program = basename_lower(tokens[index]);
  const std::set<std::string>& destructive = destructive_commands();

  if (program == "git") {
    if (index + 1 >= tokens.size()) {
      return {};
    }
    const std::string subcommand =
        lowercase(tokens[index + 1].substr(0, tokens[index + 1].find('=')));
    if (!in_set(allowed_git_subcommands(), subcommand)) {
      return "git " + subcommand +
             " can modify the repository; delegate it to a worker";
    }
    if (subcommand == "branch" || subcommand == "tag") {
      for (std::size_t i = index + 2; i < tokens.size(); ++i) {
        const std::string& argument = tokens[i];
        if (argument == "-d" || argument == "-D" || argument == "--delete" ||
            argument == "-m" || argument == "-M" || argument == "-f" ||
            argument == "--force") {
          return "git " + subcommand +
                 " with a modifying flag; delegate it to a worker";
        }
      }
    }
    if (subcommand == "remote" && index + 2 < tokens.size()) {
      const std::string& argument = tokens[index + 2];
      if (argument != "-v" && argument != "show" && argument != "get-url") {
        return "git remote changes are not allowed in supervisor exec";
      }
    }
    if (subcommand == "config") {
      for (std::size_t i = index + 2; i < tokens.size(); ++i) {
        if (tokens[i] == "--get" || tokens[i] == "--list" ||
            tokens[i] == "--get-all" || tokens[i] == "-l") {
          return {};
        }
      }
      return "git config writes are not allowed in supervisor exec";
    }
    if (subcommand == "diff") {
      for (std::size_t i = index + 2; i < tokens.size(); ++i) {
        if (tokens[i] == "--output" ||
            tokens[i].rfind("--output=", 0) == 0) {
          return "git diff --output writes a file";
        }
      }
    }
    return {};
  }

  if (program == "powershell" || program == "pwsh" || program == "cmd" ||
      program == "bash" || program == "sh" || program == "zsh") {
    for (std::size_t i = index + 1; i < tokens.size(); ++i) {
      if (tokens[i] == "-c" || tokens[i] == "/c" || tokens[i] == "-Command") {
        std::string script;
        for (std::size_t k = i + 1; k < tokens.size(); ++k) {
          if (!script.empty()) {
            script.push_back(' ');
          }
          script += tokens[k];
        }
        std::string nested_reason;
        if (!is_read_only_command(script, &nested_reason)) {
          return nested_reason;
        }
        return {};
      }
    }
    return "interactive shells are not allowed; pass a read-only command "
           "directly or delegate to a worker";
  }

  if (program == "echo" || program == "type" || program == "cat" ||
      program == "head" || program == "tail" || program == "wc" ||
      program == "find" || program == "fd" || program == "rg" ||
      program == "grep" || program == "select-string" || program == "sort" ||
      program == "uniq" || program == "jq" || program == "cut" ||
      program == "tr" || program == "diff" || program == "dir" ||
      program == "ls" || program == "pwd" || program == "where" ||
      program == "which" || program == "get-childitem" || program == "gci" ||
      program == "get-content" || program == "gc" || program == "measure-object" ||
      program == "test-path" || program == "resolve-path" || program == "stat" ||
      program == "du" || program == "tree" || program == "outline" ||
      program == "slice" || program == "get-command" || program == "gcm" ||
      program == "get-process" || program == "get-service" ||
      program == "get-item" || program == "gi" || program == "get-location" ||
      program == "gl" || program == "get-date" || program == "get-help" ||
      program == "get-member" || program == "gm" || program == "hostname" ||
      program == "whoami" || program == "systeminfo" || program == "ver" ||
      program == "uname" || program == "id" || program == "ps" ||
      program == "df" || program == "free" || program == "ipconfig" ||
      program == "netstat" || program == "tasklist" || program == "ping" ||
      program == "nslookup" || program == "mount" || program == "getmac" ||
      program == "date") {
    if (program == "find") {
      for (const auto& token : tokens) {
        if (token == "-delete" || token == "-exec" || token == "-execdir") {
          return "find with " + token + " can modify files";
        }
      }
    }
    if (program == "sort") {
      for (const auto& token : tokens) {
        if (token == "-o" || token == "--output") {
          return "sort -o writes a file";
        }
      }
    }
    return {};
  }

  if (program == "sed") {
    for (std::size_t i = index + 1; i < tokens.size(); ++i) {
      const std::string& token = tokens[i];
      if (token == "-i" || token.rfind("-i", 0) == 0 ||
          token == "--in-place") {
        return "sed in-place editing writes files";
      }
      if (token == "-f" || token.rfind("-f", 0) == 0 ||
          token == "--file" || token.rfind("--file=", 0) == 0) {
        return "sed -f script files are not allowed in supervisor exec";
      }
      if (token.find('w') != std::string::npos ||
          token.find('e') != std::string::npos) {
        if (token == "-e" || token.rfind("-e", 0) == 0 ||
            token.rfind("--expression=", 0) == 0 ||
            (!token.empty() && token[0] != '-')) {
          if (token.find('/') != std::string::npos ||
              token.find(';') != std::string::npos || token == "w" ||
              token == "e" || token.rfind("w ", 0) == 0 ||
              token.rfind("e ", 0) == 0) {
            return "sed w/e commands are not allowed in supervisor exec";
          }
        }
      }
    }
    return {};
  }

  if (program == "xargs") {
    std::vector<std::string> nested(tokens.begin() + index + 1, tokens.end());
    return inspect_segment(nested);
  }

  if (in_set(destructive, program)) {
    return "'" + program +
           "' can write, build, install or destroy state; delegate it to a "
           "worker with dispatch";
  }

  return "unrecognized command '" + program +
         "'; supervisor exec is limited to read-only inspection (delegate "
         "other work with dispatch)";
}

}  // namespace

bool is_read_only_command(std::string_view command, std::string* reason) {
  std::string why;
  if (command.empty() || trim(command).empty()) {
    if (reason != nullptr) {
      *reason = "empty command";
    }
    return false;
  }
  if (has_redirection(command, &why)) {
    if (reason != nullptr) {
      *reason = why;
    }
    return false;
  }
  for (const auto& segment : split_segments(command)) {
    why = inspect_segment(segment);
    if (!why.empty()) {
      if (reason != nullptr) {
        *reason = why;
      }
      return false;
    }
  }
  return true;
}

SupervisorBoundaryGuard::SupervisorBoundaryGuard(ExecGuardOptions options)
    : options_(options) {}

bool SupervisorBoundaryGuard::over_investigation_limit() const {
  return consecutive_ > options_.max_consecutive_investigation;
}

ExecVerdict SupervisorBoundaryGuard::inspect_exec(
    std::string_view command, int requested_timeout_ms) const {
  ExecVerdict verdict;
  verdict.effective_timeout_ms =
      requested_timeout_ms > 0 ? requested_timeout_ms : options_.default_timeout_ms;
  if (verdict.effective_timeout_ms > options_.max_timeout_ms) {
    verdict.effective_timeout_ms = options_.max_timeout_ms;
    verdict.note = "timeout clamped to the supervisor maximum of " +
                   std::to_string(options_.max_timeout_ms) + " ms";
  }

  if (over_investigation_limit()) {
    verdict.allowed = false;
    verdict.error_class = "supervisor_boundary_violation";
    verdict.reason =
        "consecutive read/exec limit reached (" +
        std::to_string(consecutive_) + " investigation turns); stop reading and "
        "delegate to a worker";
    verdict.next_actions = {"use dispatch instead",
                            "escalate to the user if the investigation is stuck"};
    return verdict;
  }

  std::string reason;
  if (!is_read_only_command(command, &reason)) {
    verdict.allowed = false;
    verdict.error_class = "supervisor_boundary_violation";
    verdict.reason = reason;
    verdict.next_actions = {"use dispatch instead"};
    return verdict;
  }
  return verdict;
}

bool SupervisorBoundaryGuard::record_investigation() {
  ++consecutive_;
  return !over_investigation_limit();
}

void SupervisorBoundaryGuard::record_productive() { consecutive_ = 0; }

}  // namespace kantoku::supervisor
