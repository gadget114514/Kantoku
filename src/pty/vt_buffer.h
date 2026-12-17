#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "pty/ecode/TerminalBuffer.h"
#include "pty/ecode/TerminalEmulator.h"

namespace kantoku::pty {

struct TerminalSize {
  int columns = 80;
  int rows = 24;
};

struct TerminalStyle {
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

struct TerminalStyledRun {
  std::string text;
  TerminalStyle style;
  bool cursor = false;
};

struct TerminalSnapshot {
  int columns = 0;
  int rows = 0;
  int cursor_row = 0;
  int cursor_column = 0;
  bool cursor_visible = true;
  std::size_t scrollback_count = 0;
  std::vector<std::string> visible;
  std::vector<std::string> scrollback;
  std::vector<std::vector<TerminalStyledRun>> styled_visible;
};

// Terminal screen buffer backed by the Ecode Terminal emulator sources
// (TerminalBuffer / TerminalEmulator): full ANSI/VT parsing, colors, SGR
// attributes, scrollback, alternate screen and cursor state.
class VtBuffer {
 public:
  VtBuffer(int columns = 80, int rows = 24);

  void feed(const std::string& data);
  void resize(int columns, int rows);

  int columns() const;
  int rows() const;
  int cursor_row() const;
  int cursor_column() const;
  std::size_t scrollback_count() const;

  void set_scrollback_limit(std::size_t limit);
  void set_response_callback(std::function<void(std::string)> callback);

  std::vector<std::string> visible_lines() const;
  std::vector<std::string> scrollback_lines() const;
  TerminalSnapshot snapshot() const;

 private:
  std::vector<TerminalStyledRun> styled_row(int row,
                                            bool cursor_visible) const;
  static std::string row_text(const TerminalBuffer::Line& line);

  TerminalBuffer buffer_;
  TerminalEmulator emulator_;
  std::string pending_utf8_;
  std::function<void(std::string)> response_callback_;
};

}  // namespace kantoku::pty
