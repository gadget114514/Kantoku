#pragma once

#include <string>
#include <string_view>

#include "tui/model.h"

namespace kantoku::tui {

// A command emitted by the UI (overlay selection, session switch, ...).  The
// host decides how to apply it.
struct UiCommand {
  std::string name;
  std::string argument;
};

// The bridge between the pure TUI state machine and the outside world
// (supervisor, session store, task store).  Tests can implement a fake host;
// kantoku-cli uses LocalTuiHost.
class TuiHost {
 public:
  virtual ~TuiHost() = default;

  // Called after input is handled and periodically while waiting for keys.
  virtual void refresh(TuiModel& model) { (void)model; }

  // Enter (follow-up) and Ctrl+S (steering) from the prompt.
  virtual void on_prompt(TuiModel& model, std::string_view text, bool steer) = 0;

  // Commands produced by overlays and shortcut keys.
  virtual void on_command(TuiModel& model, const UiCommand& command) = 0;
};

}  // namespace kantoku::tui
