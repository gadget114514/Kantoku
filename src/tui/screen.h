#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace kantoku::tui {

// Basic ANSI colours.  The numeric order mirrors the SGR palette so the
// serializer can map them with a small table.
enum class Color : std::uint8_t {
  Default = 0,
  Black,
  Red,
  Green,
  Yellow,
  Blue,
  Magenta,
  Cyan,
  White,
  BrightBlack,
  BrightRed,
  BrightGreen,
  BrightYellow,
  BrightBlue,
  BrightMagenta,
  BrightCyan,
  BrightWhite,
};

struct Style {
  Color fg = Color::Default;
  Color bg = Color::Default;
  bool bold = false;
  bool dim = false;
  bool italic = false;
  bool underline = false;
  bool reverse = false;

  bool operator==(const Style&) const = default;
};

struct Cell {
  // UTF-8 encoded glyph.  A wide glyph lives in the first cell and the cell
  // to its right is marked as a continuation with an empty text.
  std::string text = " ";
  Style style;
  bool continuation = false;

  bool operator==(const Cell&) const = default;
};

// ---- UTF-8 / display width helpers ---------------------------------------

struct Utf8Glyph {
  char32_t codepoint = 0;
  int bytes = 0;
};

Utf8Glyph decode_utf8_at(std::string_view text, std::size_t offset);
std::string encode_utf8(char32_t codepoint);
int codepoint_width(char32_t codepoint);
int display_width(std::string_view text);
std::size_t utf8_prev(std::string_view text, std::size_t offset);
std::size_t utf8_next(std::string_view text, std::size_t offset);
std::string truncate_to_width(std::string_view text, int max_width);
std::vector<std::string> wrap_text(std::string_view text, int width);

// ---- Screen buffer -------------------------------------------------------

class ScreenBuffer {
 public:
  ScreenBuffer(int width, int height);

  int width() const { return width_; }
  int height() const { return height_; }
  bool in_bounds(int x, int y) const {
    return x >= 0 && y >= 0 && x < width_ && y < height_;
  }

  void resize(int width, int height);
  void clear(Style style = {});

  const Cell& at(int x, int y) const;
  void set(int x, int y, const Cell& cell);
  void put(int x, int y, std::string_view text, Style style = {});
  void put_centered(int x, int y, int width, std::string_view text,
                    Style style = {});
  void fill(int x, int y, int width, int height, std::string_view glyph = " ",
            Style style = {});
  void hline(int x, int y, int width, std::string_view glyph = "-",
             Style style = {});
  void vline(int x, int y, int height, std::string_view glyph = "|",
             Style style = {});
  void box(int x, int y, int width, int height, bool double_line = false,
           Style style = {});
  void blit(const ScreenBuffer& source, int x, int y);
  void set_style(int x, int y, const Style& style);

  std::string row_text(int y, bool trim = true) const;
  std::vector<std::string> lines() const;

  const std::vector<Cell>& cells() const { return cells_; }
  bool operator==(const ScreenBuffer& other) const;

 private:
  int index(int x, int y) const { return y * width_ + x; }
  void normalize_wide_cells();
  void clear_glyph_at(int x, int y);

  int width_ = 0;
  int height_ = 0;
  std::vector<Cell> cells_;
  Cell blank_;
};

// ---- Diff ----------------------------------------------------------------

struct TextRun {
  int row = 0;
  int column = 0;
  std::string text;
  Style style;
};

struct DiffFrame {
  std::vector<TextRun> runs;

  bool empty() const { return runs.empty(); }
};

// Computes the minimal set of text runs that turns `previous` into `next`.
// Rows are compared glyph by glyph (a wide glyph and its continuation cell are
// treated as one unit) and adjacent changed glyphs sharing a style are merged
// into a single run.
DiffFrame diff_screens(const ScreenBuffer& previous, const ScreenBuffer& next);

}  // namespace kantoku::tui
