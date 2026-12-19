#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kantoku::rpc {

struct PtySize {
  int columns = 80;
  int rows = 24;
};

struct PtyLaunchOptions {
  // Full command line.  Empty means "the platform's interactive shell".
  std::string command;
  // Optional explicit arguments (used directly on POSIX without /bin/sh -c).
  std::vector<std::string> args;
  // Preferred default shell when `command` is empty: "powershell" or "bash".
  std::string shell;
  std::string working_directory;
  PtySize size;
  std::size_t scrollback_limit = 1000;
  // When false, output is only queued as raw bytes and not parsed into VtBuffer.
  bool enable_vt_buffer = true;
};

struct PtyRunStyle {
  bool fg_default = true;
  std::uint8_t fg_r = 204;
  std::uint8_t fg_g = 204;
  std::uint8_t fg_b = 204;
  bool bg_default = true;
  std::uint8_t bg_r = 12;
  std::uint8_t bg_g = 12;
  std::uint8_t bg_b = 12;
  bool bold = false;
  bool dim = false;
  bool italic = false;
  bool underline = false;
  bool blink = false;
  bool strikethrough = false;
};

struct PtyStyledRun {
  std::string text;
  PtyRunStyle style;
  bool cursor = false;
};

// Plain terminal screen data.  The PTY/VT types stay behind the backend; the
// core only sees strings and numbers.
struct PtyScreen {
  int columns = 0;
  int rows = 0;
  int cursor_row = 0;
  int cursor_column = 0;
  bool cursor_visible = true;
  std::size_t scrollback_count = 0;
  std::vector<std::string> visible;
  std::vector<std::string> scrollback;
  std::vector<std::vector<PtyStyledRun>> styled_visible;
};

enum class PtyEventType { Output, Exit };

struct PtyEvent {
  PtyEventType type = PtyEventType::Output;
  std::string data;
  int exit_code = -1;
};

// Boundary between the RPC layer and an optional PTY backend.
//
// The core never links against ConPTY / POSIX PTY code: hosts inject a factory
// (for example the WebView GUI when KANTOKU_ENABLE_PTY is on) and the
// dispatcher exposes pty.* over this interface only.  Implementations own the
// child process and its I/O thread, keep buffering output while detached and
// answer snapshots at any time.
class IPtyHost {
 public:
  virtual ~IPtyHost() = default;

  virtual bool start(const PtyLaunchOptions& options, std::string* error) = 0;
  virtual bool write(std::string_view data) = 0;
  virtual bool resize(PtySize size) = 0;
  virtual bool kill(int exit_code) = 0;

  virtual bool running() const = 0;
  virtual int exit_code() const = 0;

  // Blocks up to timeout_ms for buffered output or an exit event.
  virtual std::optional<PtyEvent> poll(int timeout_ms) = 0;

  // Detach stops streaming to a viewer but leaves the child alive and
  // buffering.  Attach resumes streaming; snapshots remain available either
  // way.
  virtual void attach() = 0;
  virtual void detach() = 0;
  virtual bool attached() const = 0;

  virtual PtyScreen snapshot() const = 0;
};

using PtyHostFactory = std::function<std::unique_ptr<IPtyHost>()>;

}  // namespace kantoku::rpc
