#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "tui/input.h"

namespace kantoku::tui {

struct TerminalSize {
  int columns = 80;
  int rows = 24;
};

// Raw terminal abstraction used by the TUI event loop.  Implementations exist
// for the Win32 console (Virtual Terminal output + console input records) and
// for POSIX terminals (termios + poll + SIGWINCH).
class Terminal {
 public:
  virtual ~Terminal() = default;

  virtual bool start(std::string* error) = 0;
  virtual void stop() = 0;
  virtual bool running() const = 0;
  virtual TerminalSize size() const = 0;
  virtual bool write(std::string_view data) = 0;
  virtual std::optional<KeyEvent> read_key(int timeout_ms) = 0;
};

std::unique_ptr<Terminal> make_terminal();

}  // namespace kantoku::tui
