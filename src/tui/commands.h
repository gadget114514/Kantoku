#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kantoku::tui {

struct CommandSpec {
  std::string_view name;
  std::string_view description;
  bool takes_argument = false;
};

const std::vector<CommandSpec>& command_specs();
const CommandSpec* find_command(std::string_view name);
std::vector<const CommandSpec*> filter_commands(std::string_view query);

}  // namespace kantoku::tui
