#pragma once

#include <string>

#include "tui/local_host.h"

namespace kantoku::tui {

// Runs `kantoku-cli tui`: opens the terminal, loads the workspace's sessions
// and tasks, and processes keys until the user quits.
int run_tui_command(const TuiLaunchOptions& options);

}  // namespace kantoku::tui
