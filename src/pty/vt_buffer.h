#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace kantoku::pty {

struct TerminalSize {
  int columns = 80;
  int rows = 24;
};

struct TerminalSnapshot {
  int columns = 0;
  int rows = 0;
  int cursor_row = 0;
  int cursor_column = 0;
  std::size_t scrollback_count = 0;
  std::vector<std::string> visible;
  std::vector<std::string> scrollback;
};

// A small, dependency-free VT100/ANSI screen buffer with a scrollback ring.
//
// It intentionally implements the subset of escape sequences needed to render
// interactive shells and TUI programs: cursor motion, erase, insert/delete,
// scrolling, scroll regions, save/restore and UTF-8 text. SGR attributes are
// parsed and ignored so that styled output does not corrupt the text grid.
class VtBuffer {
 public:
  VtBuffer(int columns = 80, int rows = 24);

  void feed(const std::string& data);
  void resize(int columns, int rows);

  int columns() const { return columns_; }
  int rows() const { return rows_; }
  int cursor_row() const { return cursor_row_; }
  int cursor_column() const { return cursor_column_; }
  std::size_t scrollback_count() const { return scrollback_.size(); }

  void set_scrollback_limit(std::size_t limit);
  std::size_t scrollback_limit() const { return scrollback_limit_; }

  std::vector<std::string> visible_lines() const;
  std::vector<std::string> scrollback_lines() const;
  TerminalSnapshot snapshot() const;

 private:
  enum class ParserState { Ground, Escape, Csi, String, StringEscape };

  void consume_ground(unsigned char byte);
  void reset_grid();
  void blank_row(int row);
  void put_codepoint(std::uint32_t codepoint);
  void linefeed();
  void reverse_index();
  void scroll_up(int count);
  void scroll_down(int count);

  void execute_csi(char final_byte);
  void erase_display(int mode);
  void erase_line(int mode);
  void insert_lines(int count);
  void delete_lines(int count);
  void insert_chars(int count);
  void delete_chars(int count);
  void erase_chars(int count);
  void save_cursor();
  void restore_cursor();

  void push_scrollback_row(int row);
  std::string row_text(int row, bool trim) const;
  std::string line_text(const std::vector<std::uint32_t>& line) const;

  int index(int row, int column) const {
    return row * columns_ + column;
  }
  int clamp(int value, int low, int high) const {
    return value < low ? low : (value > high ? high : value);
  }

  int columns_ = 80;
  int rows_ = 24;
  std::vector<std::uint32_t> cells_;
  int cursor_row_ = 0;
  int cursor_column_ = 0;
  bool wrap_pending_ = false;
  int scroll_top_ = 0;
  int scroll_bottom_ = 23;
  int saved_row_ = 0;
  int saved_column_ = 0;
  bool saved_wrap_ = false;

  std::deque<std::vector<std::uint32_t>> scrollback_;
  std::size_t scrollback_limit_ = 5000;

  ParserState state_ = ParserState::Ground;
  std::string csi_;
  std::uint32_t utf8_codepoint_ = 0;
  int utf8_remaining_ = 0;
};

}  // namespace kantoku::pty
