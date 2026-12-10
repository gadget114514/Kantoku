#include "tui/terminal.h"

#ifndef _WIN32

#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace kantoku::tui {
namespace {

volatile sig_atomic_t g_resized = 0;

extern "C" void kantoku_winch_handler(int) { g_resized = 1; }

}  // namespace

class PosixTerminal : public Terminal {
 public:
  bool start(std::string* error) override {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
      if (error) *error = "stdin/stdout is not a TTY (the TUI needs a terminal)";
      return false;
    }
    if (tcgetattr(STDIN_FILENO, &saved_) != 0) {
      if (error) *error = "unable to read terminal attributes";
      return false;
    }
    termios raw = saved_;
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
      if (error) *error = "unable to switch the terminal into raw mode";
      return false;
    }

    struct sigaction action {};
    action.sa_handler = &kantoku_winch_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    sigaction(SIGWINCH, &action, &saved_winch_);
    running_ = true;
    return true;
  }

  void stop() override {
    if (!running_) {
      return;
    }
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_);
    sigaction(SIGWINCH, &saved_winch_, nullptr);
    running_ = false;
  }

  bool running() const override { return running_; }

  TerminalSize size() const override {
    TerminalSize result;
    winsize window {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &window) == 0 &&
        window.ws_col > 0 && window.ws_row > 0) {
      result.columns = static_cast<int>(window.ws_col);
      result.rows = static_cast<int>(window.ws_row);
      return result;
    }
    const char* columns = std::getenv("COLUMNS");
    const char* rows = std::getenv("LINES");
    if (columns != nullptr) {
      result.columns = std::max(1, std::atoi(columns));
    }
    if (rows != nullptr) {
      result.rows = std::max(1, std::atoi(rows));
    }
    return result;
  }

  bool write(std::string_view data) override {
    std::size_t offset = 0;
    while (offset < data.size()) {
      const ssize_t written =
          ::write(STDOUT_FILENO, data.data() + offset, data.size() - offset);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      offset += static_cast<std::size_t>(written);
    }
    return true;
  }

  std::optional<KeyEvent> read_key(int timeout_ms) override {
    if (!keys_.empty()) {
      KeyEvent key = std::move(keys_.front());
      keys_.pop_front();
      return key;
    }
    if (!running_) {
      return std::nullopt;
    }
    if (g_resized != 0) {
      g_resized = 0;
      const TerminalSize current = size();
      KeyEvent key;
      key.type = KeyType::Resize;
      key.width = current.columns;
      key.height = current.rows;
      return key;
    }

    pollfd descriptor {};
    descriptor.fd = STDIN_FILENO;
    descriptor.events = POLLIN;
    const int ready = poll(&descriptor, 1, timeout_ms);
    if (ready < 0) {
      if (errno == EINTR) {
        if (g_resized != 0) {
          g_resized = 0;
          const TerminalSize current = size();
          KeyEvent key;
          key.type = KeyType::Resize;
          key.width = current.columns;
          key.height = current.rows;
          return key;
        }
      }
      return std::nullopt;
    }
    if (ready == 0) {
      return std::nullopt;
    }

    char buffer[256];
    const ssize_t count = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (count <= 0) {
      return std::nullopt;
    }
    std::vector<KeyEvent> parsed =
        parser_.feed(std::string_view(buffer, static_cast<std::size_t>(count)));
    if (parser_.has_pending()) {
      // Give a split escape sequence (or UTF-8 glyph) one short extra chance
      // to arrive before interpreting a lone ESC as the Escape key.
      pollfd continuation {};
      continuation.fd = STDIN_FILENO;
      continuation.events = POLLIN;
      if (poll(&continuation, 1, 10) > 0) {
        char more[128];
        const ssize_t extra = ::read(STDIN_FILENO, more, sizeof(more));
        if (extra > 0) {
          std::vector<KeyEvent> next = parser_.feed(
              std::string_view(more, static_cast<std::size_t>(extra)));
          parsed.insert(parsed.end(), next.begin(), next.end());
        }
      }
    }
    std::vector<KeyEvent> flushed = parser_.flush_lone_escape();
    parsed.insert(parsed.end(), flushed.begin(), flushed.end());
    for (auto& key : parsed) {
      keys_.push_back(std::move(key));
    }
    if (keys_.empty()) {
      return std::nullopt;
    }
    KeyEvent key = std::move(keys_.front());
    keys_.pop_front();
    return key;
  }

 private:
  termios saved_ {};
  struct sigaction saved_winch_ {};
  bool running_ = false;
  KeyParser parser_;
  std::deque<KeyEvent> keys_;
};

std::unique_ptr<Terminal> make_terminal() {
  return std::make_unique<PosixTerminal>();
}

}  // namespace kantoku::tui

#endif  // !_WIN32
