#pragma once

#include <string>
#include <string_view>

namespace kantoku::exec {

// Risk classification for shell commands proposed by an agent.
struct CommandRisk {
  bool dangerous = false;
  std::string reason;
};

// True when a command is destructive enough that it should not run
// automatically. The agent loop turns dangerous commands into chat
// suggestion cards so the user can explicitly run or copy them.
CommandRisk classify_command_risk(std::string_view command);

}  // namespace kantoku::exec
