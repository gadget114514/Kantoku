#include "core/exec/command_risk.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

namespace kantoku::exec {
namespace {

std::string lowercase(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (const char ch : text) {
    result.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(ch))));
  }
  return result;
}

std::string trim(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::string basename_lower(std::string token) {
  std::replace(token.begin(), token.end(), '\\', '/');
  const std::size_t slash = token.find_last_of('/');
  if (slash != std::string::npos) {
    token = token.substr(slash + 1);
  }
  token = lowercase(token);
  for (const char* suffix : {".exe", ".cmd", ".bat", ".com"}) {
    const std::string suffix_text(suffix);
    if (token.size() > suffix_text.size() &&
        token.compare(token.size() - suffix_text.size(), suffix_text.size(),
                      suffix_text) == 0) {
      token.resize(token.size() - suffix_text.size());
    }
  }
  return token;
}

using Segment = std::vector<std::string>;

bool is_separator(char ch) {
  return ch == ';' || ch == '\n' || ch == '|' || ch == '&' || ch == '(' ||
         ch == ')' || ch == '`';
}

std::vector<Segment> split_segments(std::string_view command) {
  std::vector<Segment> segments;
  Segment current;
  std::string token;
  char quote = 0;
  bool escaped = false;

  auto flush_token = [&]() {
    if (!token.empty()) {
      current.push_back(std::move(token));
      token.clear();
    }
  };
  auto flush_segment = [&]() {
    flush_token();
    if (!current.empty()) {
      segments.push_back(std::move(current));
      current.clear();
    }
  };

  for (std::size_t i = 0; i < command.size(); ++i) {
    const char ch = command[i];
    if (escaped) {
      token.push_back(ch);
      escaped = false;
      continue;
    }
    if (quote != 0) {
      if (ch == quote) {
        quote = 0;
        continue;
      }
      if (ch == '\\' && quote == '"' && i + 1 < command.size()) {
        const char next = command[i + 1];
        if (next == '"' || next == '\\') {
          escaped = true;
          continue;
        }
      }
      token.push_back(ch);
      continue;
    }
    if (ch == '\'' || ch == '"') {
      quote = ch;
      continue;
    }
    if (ch == '\\' && i + 1 < command.size()) {
      const char next = command[i + 1];
      if (next == ' ' || next == '"' || next == '\'' || next == '\\') {
        escaped = true;
        continue;
      }
    }
    if (is_separator(ch)) {
      flush_segment();
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      flush_token();
      continue;
    }
    token.push_back(ch);
  }
  flush_segment();
  return segments;
}

bool contains_token(const Segment& tokens, std::size_t start,
                    std::initializer_list<std::string_view> values) {
  for (std::size_t i = start; i < tokens.size(); ++i) {
    const std::string token = lowercase(tokens[i]);
    for (const std::string_view value : values) {
      if (token == value) {
        return true;
      }
    }
  }
  return false;
}

bool starts_with(const std::string& value, std::string_view prefix) {
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

bool is_env_assignment(const std::string& token) {
  if (token.empty() || token[0] == '-' || token[0] == '/') {
    return false;
  }
  const std::size_t equals = token.find('=');
  return equals != std::string::npos && equals > 0 &&
         token.find_first_of(" \t") == std::string::npos;
}

std::string join_tokens(const Segment& tokens, std::size_t start) {
  std::string result;
  for (std::size_t i = start; i < tokens.size(); ++i) {
    if (!result.empty()) {
      result.push_back(' ');
    }
    result += tokens[i];
  }
  return result;
}

CommandRisk classify_impl(std::string_view command, int depth);

CommandRisk dangerous(std::string reason) {
  return {true, std::move(reason)};
}

CommandRisk inspect_segment(const Segment& tokens, int depth,
                            bool previous_download) {
  std::size_t index = 0;
  while (index < tokens.size()) {
    const std::string lowered = lowercase(tokens[index]);
    if (is_env_assignment(tokens[index]) || lowered == "sudo" ||
        lowered == "time" || lowered == "command" || lowered == "nohup" ||
        lowered == "env" || lowered == "call") {
      ++index;
      continue;
    }
    break;
  }
  if (index >= tokens.size()) {
    return {};
  }

  const std::string program = basename_lower(tokens[index]);

  // Download-and-execute pipelines (`curl ... | sh`).
  if ((program == "sh" || program == "bash" || program == "zsh" ||
       program == "pwsh" || program == "powershell" || program == "cmd" ||
       program == "iex" || program == "invoke-expression" ||
       program == "python" || program == "python3" || program == "node" ||
       program == "perl" || program == "ruby") &&
      previous_download) {
    return dangerous("pipes a downloaded script into an interpreter");
  }

  // Nested shell invocation (`pwsh -c "..."`, `cmd /c ...`, `bash -c ...`).
  if (program == "powershell" || program == "pwsh" || program == "cmd" ||
      program == "bash" || program == "sh" || program == "zsh" ||
      program == "dash" || program == "fish" || program == "wsl") {
    for (std::size_t i = index + 1; i < tokens.size(); ++i) {
      const std::string flag = lowercase(tokens[i]);
      if (flag == "-encodedcommand" || flag == "-enc" || flag == "-ec") {
        return dangerous("encoded shell command cannot be inspected safely");
      }
      if (flag == "-c" || flag == "-command" || flag == "--command" ||
          flag == "/c" || flag == "/k") {
        if (i + 1 < tokens.size() && depth < 4) {
          const CommandRisk nested =
              classify_impl(join_tokens(tokens, i + 1), depth + 1);
          if (nested.dangerous) {
            return nested;
          }
        }
        return {};
      }
    }
    return {};
  }

  static const std::set<std::string> delete_commands = {
      "rm",          "rmdir",      "del",      "erase",
      "rd",          "remove-item", "ri",      "clear-content",
      "shred",       "truncate",   "unlink",   "sdel",
      "rimraf",      "rmtree",
  };
  if (delete_commands.count(program) != 0 || starts_with(program, "mkfs")) {
    if (starts_with(program, "mkfs")) {
      return dangerous("formats a filesystem");
    }
    return dangerous("deletes files or directories");
  }

  if (program == "find") {
    if (contains_token(tokens, index + 1, {"-delete"})) {
      return dangerous("find -delete removes files");
    }
    if (contains_token(tokens, index + 1, {"-exec", "-execdir"})) {
      for (std::size_t i = index + 1; i < tokens.size(); ++i) {
        const std::string candidate = basename_lower(tokens[i]);
        if (delete_commands.count(candidate) != 0) {
          return dangerous("find -exec runs a destructive command");
        }
      }
    }
  }

  if (program == "xargs") {
    for (std::size_t i = index + 1; i < tokens.size(); ++i) {
      const std::string candidate = basename_lower(tokens[i]);
      if (delete_commands.count(candidate) != 0) {
        return dangerous("xargs runs a destructive command");
      }
    }
  }

  if (program == "git") {
    std::size_t cursor = index + 1;
    std::string subcommand;
    while (cursor < tokens.size()) {
      const std::string token = lowercase(tokens[cursor]);
      if (token == "-c" || token == "-C" || token == "--git-dir" ||
          token == "--work-tree" || token == "--namespace" ||
          token == "--config-env") {
        cursor += 2;
        continue;
      }
      if (!token.empty() && token[0] == '-') {
        ++cursor;
        continue;
      }
      subcommand = token;
      break;
    }
    const std::size_t args = cursor + 1;
    if (subcommand == "reset" &&
        contains_token(tokens, args, {"--hard", "--merge", "--keep"})) {
      return dangerous("git reset discards uncommitted changes");
    }
    if (subcommand == "clean") {
      for (std::size_t i = args; i < tokens.size(); ++i) {
        const std::string token = lowercase(tokens[i]);
        if (token == "--force") {
          return dangerous("git clean removes untracked files");
        }
        if (token.size() >= 2 && token[0] == '-' && token[1] != '-' &&
            token.find('f') != std::string::npos) {
          return dangerous("git clean removes untracked files");
        }
      }
    }
    if (subcommand == "push") {
      for (std::size_t i = args; i < tokens.size(); ++i) {
        const std::string token = lowercase(tokens[i]);
        if (token == "--force" || token == "--force-with-lease" ||
            starts_with(token, "--force-with-lease=") ||
            token == "--force-if-includes" || token == "-f" ||
            token == "--mirror" || token == "--delete" || token == "-d" ||
            (!token.empty() && token[0] == '+') ||
            (token.find(':') != std::string::npos &&
             token.find("://") == std::string::npos)) {
          return dangerous("git push force/delete rewrites remote history");
        }
      }
    }
    if (subcommand == "branch" &&
        (contains_token(tokens, args, {"-d", "--delete", "-f", "--force"}))) {
      return dangerous("git branch delete/force removes branches");
    }
    if (subcommand == "checkout" &&
        (contains_token(tokens, args, {"--", "-f", "--force"}))) {
      return dangerous("git checkout discards working tree changes");
    }
    if (subcommand == "restore") {
      const bool staged_only = contains_token(tokens, args, {"--staged", "-s"});
      const bool worktree = contains_token(tokens, args, {"--worktree", "-w"});
      if (!staged_only || worktree) {
        return dangerous("git restore discards working tree changes");
      }
    }
    if (subcommand == "stash" &&
        contains_token(tokens, args, {"drop", "clear"})) {
      return dangerous("git stash drop/clear permanently removes stashes");
    }
    if (subcommand == "rm") {
      return dangerous("git rm removes tracked files");
    }
    if (subcommand == "filter-branch" || subcommand == "filter-repo") {
      return dangerous("git history rewriting is destructive");
    }
  }

  static const std::set<std::string> system_destructive = {
      "format",       "diskpart",         "fdisk",
      "parted",       "dd",               "shutdown",
      "reboot",       "poweroff",         "halt",
      "stop-computer", "restart-computer", "clear-disk",
      "format-volume", "taskkill",        "kill",
      "killall",      "pkill",            "stop-process",
      "spps",         "tskill",
  };
  if (system_destructive.count(program) != 0) {
    return dangerous("destructive system or process operation");
  }

  if (program == "chmod" || program == "chown" || program == "chgrp") {
    for (std::size_t i = index + 1; i < tokens.size(); ++i) {
      const std::string token = tokens[i];
      if (token.size() >= 2 && token[0] == '-' && token[1] != '-' &&
          token.find('R') != std::string::npos) {
        return dangerous("recursively changes permissions or ownership");
      }
    }
  }
  if (program == "icacls" || program == "takeown" || program == "cacls") {
    return dangerous("changes ACLs or file ownership");
  }

  if (program == "reg" &&
      contains_token(tokens, index + 1, {"delete", "add", "import"})) {
    return dangerous("modifies the Windows registry");
  }
  if (program == "sc" &&
      contains_token(tokens, index + 1, {"delete", "config", "stop"})) {
    return dangerous("modifies or stops a Windows service");
  }
  if (program == "schtasks" &&
      contains_token(tokens, index + 1, {"/delete", "/create", "/change"})) {
    return dangerous("modifies Windows scheduled tasks");
  }

  if ((program == "npm" || program == "pnpm" || program == "yarn") &&
      contains_token(tokens, index + 1, {"publish"})) {
    return dangerous("publishes a package");
  }
  if (program == "twine" &&
      contains_token(tokens, index + 1, {"upload"})) {
    return dangerous("publishes a package");
  }
  if (program == "cargo" &&
      contains_token(tokens, index + 1, {"publish"})) {
    return dangerous("publishes a package");
  }
  if (program == "docker") {
    if (contains_token(tokens, index + 1, {"prune"})) {
      return dangerous("prunes Docker images, containers or volumes");
    }
    if (contains_token(tokens, index + 1, {"rm", "rmi"})) {
      return dangerous("removes Docker containers or images");
    }
  }
  if (program == "kubectl" &&
      contains_token(tokens, index + 1, {"delete"})) {
    return dangerous("deletes Kubernetes resources");
  }
  if (program == "helm" &&
      contains_token(tokens, index + 1, {"uninstall", "delete"})) {
    return dangerous("uninstalls a Helm release");
  }

  if (program == "iex" || program == "invoke-expression") {
    return dangerous("evaluates dynamically constructed code");
  }

  return {};
}

CommandRisk classify_impl(std::string_view command, int depth) {
  static const std::set<std::string> download_programs = {
      "curl", "wget", "iwr", "invoke-webrequest", "invoke-restmethod",
  };

  const std::vector<Segment> segments = split_segments(command);
  bool previous_download = false;
  for (const Segment& tokens : segments) {
    const CommandRisk risk =
        inspect_segment(tokens, depth, previous_download);
    if (risk.dangerous) {
      return risk;
    }
    std::size_t index = 0;
    while (index < tokens.size() &&
           (is_env_assignment(tokens[index]) ||
            lowercase(tokens[index]) == "sudo" ||
            lowercase(tokens[index]) == "time" ||
            lowercase(tokens[index]) == "command")) {
      ++index;
    }
    previous_download =
        index < tokens.size() &&
        download_programs.count(basename_lower(tokens[index])) != 0;
  }
  return {};
}

}  // namespace

CommandRisk classify_command_risk(std::string_view command) {
  const std::string lowered = lowercase(command);
  if (trim(lowered).empty()) {
    return {};
  }

  // Raw pattern checks catch SQL and inline script calls whose destructive
  // keyword is inside a quoted string or another interpreter's snippet.
  for (const std::string_view needle :
       {"drop table", "drop database", "drop schema", "truncate table",
        "invoke-expression", "remove-item", "shutil.rmtree", "os.removetree",
        "fs.rmSync", "fs.rm("}) {
    if (lowered.find(needle) != std::string::npos) {
      if (needle == "drop table" || needle == "drop database" ||
          needle == "drop schema" || needle == "truncate table") {
        return {true, "runs a destructive SQL statement"};
      }
      if (needle == "invoke-expression") {
        return {true, "evaluates dynamically constructed code"};
      }
      if (needle == "remove-item") {
        return {true, "deletes files or directories"};
      }
      return {true, "deletes files from a script"};
    }
  }

  return classify_impl(command, 0);
}

}  // namespace kantoku::exec
