#include "tui/commands.h"

#include "tui/model.h"

namespace kantoku::tui {

const std::vector<CommandSpec>& command_specs() {
  static const std::vector<CommandSpec> specs = {
      {"workspace", "Switch workspace or pin a recent one", true},
      {"tree", "Browse the session tree and switch branches", false},
      {"project", "Create or switch a project section", true},
      {"move", "Move a session under another parent", true},
      {"connect", "Connect two sessions through a port", true},
      {"pin", "Pin workspaces, projects or sessions", true},
      {"tasks", "Inspect the task DAG and open a task", false},
      {"graph", "Show the workspace session graph", false},
      {"triage", "Handle escalations and triage cards", false},
      {"mcp", "Inspect MCP servers and their tools", false},
      {"prune", "Exclude old tool output from the context", false},
      {"compact", "Compact the current context", false},
      {"branch", "Branch from an earlier timeline entry", false},
      {"resume", "Resume another session", true},
      {"model", "Choose the model for this session", true},
      {"help", "Show key bindings and commands", false},
      {"clear", "Clear the local timeline view", false},
      {"steer", "Send text as steering input", true},
      {"followup", "Send text as a follow-up", true},
      {"quit", "Leave the TUI", false},
  };
  return specs;
}

const CommandSpec* find_command(std::string_view name) {
  for (const CommandSpec& spec : command_specs()) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

std::vector<const CommandSpec*> filter_commands(std::string_view query) {
  std::vector<const CommandSpec*> matches;
  const std::string needle = lower_copy(trim_copy(query));
  for (const CommandSpec& spec : command_specs()) {
    if (needle.empty()) {
      matches.push_back(&spec);
      continue;
    }
    const std::string haystack =
        lower_copy(std::string(spec.name) + " " + std::string(spec.description));
    if (haystack.find(needle) != std::string::npos) {
      matches.push_back(&spec);
    }
  }
  return matches;
}

}  // namespace kantoku::tui
