#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pty/vt_buffer.h"

namespace kantoku::pty {

struct TerminalLaunchOptions {
  std::string command = "cmd.exe";
  std::vector<std::string> args;
  std::string working_directory;
  TerminalSize size;
  std::size_t scrollback_limit = 5000;
  bool enable_vt_buffer = true;
};

enum class TerminalEventType { Output, Exit };

struct TerminalEvent {
  TerminalEventType type = TerminalEventType::Output;
  std::string data;
  int exit_code = -1;
};

// OS-independent terminal host boundary.
//
// The core never sees ConPTY / POSIX PTY types: only this interface is exposed
// by the optional kantoku_pty module. Backends own their child process and an
// I/O thread, keeping it alive across detach while the VT buffer keeps
// accumulating output for later snapshots.
class ITerminalHost {
 public:
  virtual ~ITerminalHost() = default;

  virtual bool start(const TerminalLaunchOptions& options,
                     std::string* error) = 0;
  virtual bool write(std::string_view data) = 0;
  virtual bool resize(TerminalSize size) = 0;

  // Terminates the whole process tree (Job Object on Windows).
  virtual bool kill(int exit_code) = 0;

  virtual bool running() const = 0;
  virtual int exit_code() const = 0;

  // Blocks up to timeout_ms for buffered output or an exit event.
  virtual std::optional<TerminalEvent> poll(int timeout_ms) = 0;

  // Detach stops streaming to a viewer but leaves the child alive and
  // buffering. Attach resumes streaming; snapshots remain available either way.
  virtual void detach() = 0;
  virtual void attach() = 0;
  virtual bool attached() const = 0;

  virtual TerminalSnapshot snapshot() const = 0;
  virtual void set_scrollback_limit(std::size_t limit) = 0;

  // Number of live processes still owned by the host's Job Object.
  virtual std::size_t active_process_count() const = 0;
};

std::unique_ptr<ITerminalHost> make_terminal_host();

}  // namespace kantoku::pty
