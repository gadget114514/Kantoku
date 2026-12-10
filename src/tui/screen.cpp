#include "tui/screen.h"

#include <algorithm>

namespace kantoku::tui {
namespace {

constexpr char32_t kReplacement = 0xFFFD;

bool is_continuation_byte(unsigned char byte) {
  return (byte & 0xC0) == 0x80;
}

bool in_range(char32_t value, char32_t low, char32_t high) {
  return value >= low && value <= high;
}

}  // namespace

Utf8Glyph decode_utf8_at(std::string_view text, std::size_t offset) {
  if (offset >= text.size()) {
    return {};
  }
  const unsigned char lead = static_cast<unsigned char>(text[offset]);
  if (lead < 0x80) {
    return {lead, 1};
  }

  int needed = 0;
  char32_t codepoint = 0;
  if ((lead & 0xE0) == 0xC0) {
    needed = 1;
    codepoint = lead & 0x1F;
  } else if ((lead & 0xF0) == 0xE0) {
    needed = 2;
    codepoint = lead & 0x0F;
  } else if ((lead & 0xF8) == 0xF0) {
    needed = 3;
    codepoint = lead & 0x07;
  } else {
    return {kReplacement, 1};
  }

  if (offset + 1 + static_cast<std::size_t>(needed) > text.size()) {
    return {};
  }
  for (int i = 1; i <= needed; ++i) {
    const unsigned char byte = static_cast<unsigned char>(text[offset + i]);
    if (!is_continuation_byte(byte)) {
      return {kReplacement, 1};
    }
    codepoint = (codepoint << 6) | (byte & 0x3F);
  }
  return {codepoint, needed + 1};
}

std::string encode_utf8(char32_t codepoint) {
  std::string out;
  if (codepoint < 0x80) {
    out.push_back(static_cast<char>(codepoint));
  } else if (codepoint < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
    out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
  } else if (codepoint < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
    out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
    out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
  }
  return out;
}

int codepoint_width(char32_t codepoint) {
  if (codepoint == 0) {
    return 0;
  }
  // Control characters never occupy a cell.
  if (codepoint < 0x20 || in_range(codepoint, 0x7F, 0x9F)) {
    return 0;
  }
  // Combining marks and zero-width formatting characters.
  if (in_range(codepoint, 0x0300, 0x036F) ||
      in_range(codepoint, 0x1AB0, 0x1AFF) ||
      in_range(codepoint, 0x1DC0, 0x1DFF) ||
      in_range(codepoint, 0x20D0, 0x20FF) ||
      in_range(codepoint, 0xFE00, 0xFE0F) ||
      in_range(codepoint, 0xFE20, 0xFE2F) || codepoint == 0x200B ||
      codepoint == 0x200C || codepoint == 0x200D || codepoint == 0x2060) {
    return 0;
  }
  // East Asian wide / full-width ranges (the common subset).
  if (codepoint >= 0x1100 &&
      (codepoint <= 0x115F || codepoint == 0x2329 || codepoint == 0x232A ||
       (in_range(codepoint, 0x2E80, 0xA4CF) && codepoint != 0x303F) ||
       in_range(codepoint, 0xAC00, 0xD7A3) ||
       in_range(codepoint, 0xF900, 0xFAFF) ||
       in_range(codepoint, 0xFE10, 0xFE19) ||
       in_range(codepoint, 0xFE30, 0xFE6F) ||
       in_range(codepoint, 0xFF00, 0xFF60) ||
       in_range(codepoint, 0xFFE0, 0xFFE6) ||
       in_range(codepoint, 0x1F300, 0x1FAFF) ||
       in_range(codepoint, 0x20000, 0x3FFFD))) {
    return 2;
  }
  return 1;
}

int display_width(std::string_view text) {
  int width = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const Utf8Glyph glyph = decode_utf8_at(text, offset);
    if (glyph.bytes == 0) {
      break;
    }
    width += codepoint_width(glyph.codepoint);
    offset += static_cast<std::size_t>(glyph.bytes);
  }
  return width;
}

std::size_t utf8_prev(std::string_view text, std::size_t offset) {
  if (offset == 0 || text.empty()) {
    return 0;
  }
  std::size_t position = std::min(offset - 1, text.size() - 1);
  while (position > 0 &&
         is_continuation_byte(static_cast<unsigned char>(text[position]))) {
    --position;
  }
  return position;
}

std::size_t utf8_next(std::string_view text, std::size_t offset) {
  if (offset >= text.size()) {
    return text.size();
  }
  const Utf8Glyph glyph = decode_utf8_at(text, offset);
  if (glyph.bytes <= 0) {
    return text.size();
  }
  return std::min(text.size(), offset + static_cast<std::size_t>(glyph.bytes));
}

std::string truncate_to_width(std::string_view text, int max_width) {
  if (max_width <= 0) {
    return {};
  }
  std::string out;
  int width = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const Utf8Glyph glyph = decode_utf8_at(text, offset);
    if (glyph.bytes == 0) {
      break;
    }
    const int glyph_width = codepoint_width(glyph.codepoint);
    if (width + glyph_width > max_width) {
      break;
    }
    out.append(text.substr(offset, static_cast<std::size_t>(glyph.bytes)));
    width += glyph_width;
    offset += static_cast<std::size_t>(glyph.bytes);
  }
  return out;
}

std::vector<std::string> wrap_text(std::string_view text, int width) {
  std::vector<std::string> lines;
  if (width <= 0) {
    return lines;
  }

  std::string current;
  int current_width = 0;
  auto flush = [&]() {
    lines.push_back(current);
    current.clear();
    current_width = 0;
  };

  std::size_t offset = 0;
  while (offset < text.size()) {
    const Utf8Glyph glyph = decode_utf8_at(text, offset);
    if (glyph.bytes == 0) {
      break;
    }
    offset += static_cast<std::size_t>(glyph.bytes);

    if (glyph.codepoint == '\r') {
      continue;
    }
    if (glyph.codepoint == '\n') {
      flush();
      continue;
    }

    const int glyph_width = codepoint_width(glyph.codepoint);
    const std::string encoded = encode_utf8(glyph.codepoint);
    if (glyph_width == 0) {
      if (!current.empty()) {
        current += encoded;
      }
      continue;
    }
    if (glyph.codepoint == ' ' && current.empty()) {
      continue;  // Never start a wrapped line with a space.
    }

    if (current_width + glyph_width > width && !current.empty()) {
      const std::size_t space = current.rfind(' ');
      if (space != std::string::npos && space + 1 < current.size()) {
        std::string rest = current.substr(space + 1);
        current.resize(space);
        lines.push_back(current);
        current = std::move(rest);
        current_width = display_width(current);
      } else {
        lines.push_back(current);
        current.clear();
        current_width = 0;
      }
      if (glyph.codepoint == ' ') {
        continue;  // The break already consumed this separator.
      }
    }

    current += encoded;
    current_width += glyph_width;
  }
  lines.push_back(current);
  return lines;
}

// ---- ScreenBuffer --------------------------------------------------------

ScreenBuffer::ScreenBuffer(int width, int height)
    : width_(std::max(1, width)), height_(std::max(1, height)) {
  cells_.assign(static_cast<std::size_t>(width_) * height_, Cell{});
}

void ScreenBuffer::resize(int width, int height) {
  width = std::max(1, width);
  height = std::max(1, height);
  if (width == width_ && height == height_) {
    return;
  }
  std::vector<Cell> resized(static_cast<std::size_t>(width) * height, Cell{});
  const int copy_width = std::min(width, width_);
  const int copy_height = std::min(height, height_);
  for (int row = 0; row < copy_height; ++row) {
    for (int column = 0; column < copy_width; ++column) {
      resized[static_cast<std::size_t>(row) * width + column] =
          cells_[static_cast<std::size_t>(row) * width_ + column];
    }
  }
  cells_.swap(resized);
  width_ = width;
  height_ = height;
  normalize_wide_cells();
}

void ScreenBuffer::normalize_wide_cells() {
  // Rebuild every row glyph by glyph so that a resize which cuts a wide glyph
  // (or drops its continuation cell) cannot leave orphaned halves behind.
  for (int row = 0; row < height_; ++row) {
    std::vector<Cell> rebuilt(static_cast<std::size_t>(width_), Cell{});
    int source = 0;
    int destination = 0;
    while (source < width_) {
      const Cell& cell = cells_[index(source, row)];
      if (cell.continuation) {
        ++source;
        continue;
      }
      const int glyph_width = display_width(cell.text);
      if (glyph_width <= 0) {
        if (destination > 0) {
          rebuilt[static_cast<std::size_t>(destination - 1)].text += cell.text;
        }
        ++source;
        continue;
      }
      if (glyph_width >= 2) {
        if (destination + 1 < width_) {
          rebuilt[static_cast<std::size_t>(destination)] = cell;
          rebuilt[static_cast<std::size_t>(destination + 1)] =
              Cell{"", cell.style, true};
          destination += 2;
        } else {
          rebuilt[static_cast<std::size_t>(destination)] =
              Cell{" ", cell.style};
          ++destination;
        }
        source += 1;
        if (source < width_ && cells_[index(source, row)].continuation) {
          ++source;
        }
        continue;
      }
      rebuilt[static_cast<std::size_t>(destination)] = cell;
      ++destination;
      ++source;
    }
    for (int column = 0; column < width_; ++column) {
      cells_[index(column, row)] = std::move(rebuilt[column]);
    }
  }
}

void ScreenBuffer::clear(Style style) {
  for (auto& cell : cells_) {
    cell = Cell{" ", style, false};
  }
}

const Cell& ScreenBuffer::at(int x, int y) const {
  if (!in_bounds(x, y)) {
    return blank_;
  }
  return cells_[index(x, y)];
}

void ScreenBuffer::clear_glyph_at(int x, int y) {
  if (!in_bounds(x, y)) {
    return;
  }
  Cell& cell = cells_[index(x, y)];
  if (cell.continuation) {
    int previous = x - 1;
    while (previous >= 0 && cells_[index(previous, y)].continuation) {
      --previous;
    }
    if (previous >= 0) {
      Cell& head = cells_[index(previous, y)];
      head = Cell{" ", head.style};
    }
    cell = Cell{};
    return;
  }
  if (display_width(cell.text) >= 2) {
    int next = x + 1;
    while (next < width_ && cells_[index(next, y)].continuation) {
      cells_[index(next, y)] = Cell{};
      ++next;
    }
  }
}

void ScreenBuffer::set(int x, int y, const Cell& cell) {
  if (!in_bounds(x, y) || cell.continuation) {
    // Continuation cells are bookkeeping owned by put()/blit(); overwriting
    // one on its own would orphan the wide glyph it belongs to.
    return;
  }
  clear_glyph_at(x, y);
  cells_[index(x, y)] = cell;
}

void ScreenBuffer::put(int x, int y, std::string_view text, Style style) {
  if (!in_bounds(x, y)) {
    return;
  }
  int column = x;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const Utf8Glyph glyph = decode_utf8_at(text, offset);
    if (glyph.bytes == 0) {
      break;
    }
    offset += static_cast<std::size_t>(glyph.bytes);
    if (glyph.codepoint < 0x20 || glyph.codepoint == 0x7F) {
      continue;  // Implicit newlines/tabs are handled by wrap_text.
    }
    const int glyph_width = codepoint_width(glyph.codepoint);
    if (glyph_width == 0) {
      int previous = column - 1;
      while (previous >= x && cells_[index(previous, y)].continuation) {
        --previous;
      }
      if (previous >= x) {
        cells_[index(previous, y)].text += encode_utf8(glyph.codepoint);
      }
      continue;
    }
    if (column + glyph_width > width_) {
      break;
    }
    set(column, y, Cell{encode_utf8(glyph.codepoint), style, false});
    if (glyph_width == 2) {
      clear_glyph_at(column + 1, y);
      cells_[index(column + 1, y)] = Cell{"", style, true};
    }
    column += glyph_width;
  }
}

void ScreenBuffer::put_centered(int x, int y, int width,
                                std::string_view text, Style style) {
  const std::string clipped = truncate_to_width(text, width);
  const int padding = std::max(0, (width - display_width(clipped)) / 2);
  put(x + padding, y, clipped, style);
}

void ScreenBuffer::fill(int x, int y, int width, int height,
                        std::string_view glyph, Style style) {
  for (int row = y; row < y + height; ++row) {
    for (int column = x; column < x + width; ++column) {
      put(column, row, glyph, style);
    }
  }
}

void ScreenBuffer::hline(int x, int y, int width, std::string_view glyph,
                         Style style) {
  fill(x, y, width, 1, glyph, style);
}

void ScreenBuffer::vline(int x, int y, int height, std::string_view glyph,
                         Style style) {
  fill(x, y, 1, height, glyph, style);
}

void ScreenBuffer::box(int x, int y, int width, int height, bool double_line,
                       Style style) {
  if (width <= 0 || height <= 0) {
    return;
  }
  if (width == 1 || height == 1) {
    fill(x, y, width, height, " ", style);
    return;
  }
  const std::string_view horizontal = double_line ? "\u2550" : "\u2500";
  const std::string_view vertical = double_line ? "\u2551" : "\u2502";
  const std::string_view top_left = double_line ? "\u2554" : "\u250C";
  const std::string_view top_right = double_line ? "\u2557" : "\u2510";
  const std::string_view bottom_left = double_line ? "\u255A" : "\u2514";
  const std::string_view bottom_right = double_line ? "\u255D" : "\u2518";

  hline(x + 1, y, width - 2, horizontal, style);
  hline(x + 1, y + height - 1, width - 2, horizontal, style);
  vline(x, y + 1, height - 2, vertical, style);
  vline(x + width - 1, y + 1, height - 2, vertical, style);
  put(x, y, top_left, style);
  put(x + width - 1, y, top_right, style);
  put(x, y + height - 1, bottom_left, style);
  put(x + width - 1, y + height - 1, bottom_right, style);
}

void ScreenBuffer::blit(const ScreenBuffer& source, int x, int y) {
  // Clear the destination rectangle first so the source's wide-glyph pairs
  // land on a clean grid, then copy the cells verbatim.
  fill(x, y, source.width(), source.height(), " ", Style{});
  for (int row = 0; row < source.height(); ++row) {
    if (y + row < 0 || y + row >= height_) {
      continue;
    }
    for (int column = 0; column < source.width(); ++column) {
      if (x + column < 0 || x + column >= width_) {
        continue;
      }
      cells_[index(x + column, y + row)] =
          source.cells_[static_cast<std::size_t>(row) * source.width() +
                        static_cast<std::size_t>(column)];
    }
  }
}

void ScreenBuffer::set_style(int x, int y, const Style& style) {
  if (!in_bounds(x, y)) {
    return;
  }
  cells_[index(x, y)].style = style;
}

std::string ScreenBuffer::row_text(int y, bool trim) const {
  if (y < 0 || y >= height_) {
    return {};
  }
  std::string out;
  for (int column = 0; column < width_; ++column) {
    const Cell& cell = cells_[index(column, y)];
    if (cell.continuation) {
      continue;
    }
    out += cell.text;
  }
  if (trim) {
    while (!out.empty() && out.back() == ' ') {
      out.pop_back();
    }
  }
  return out;
}

std::vector<std::string> ScreenBuffer::lines() const {
  std::vector<std::string> result;
  result.reserve(static_cast<std::size_t>(height_));
  for (int row = 0; row < height_; ++row) {
    result.push_back(row_text(row));
  }
  return result;
}

bool ScreenBuffer::operator==(const ScreenBuffer& other) const {
  return width_ == other.width_ && height_ == other.height_ &&
         cells_ == other.cells_;
}

// ---- Diff ----------------------------------------------------------------

DiffFrame diff_screens(const ScreenBuffer& previous, const ScreenBuffer& next) {
  DiffFrame frame;
  const bool size_changed = previous.width() != next.width() ||
                            previous.height() != next.height();
  const int width = next.width();
  const int height = next.height();

  auto cell_changed = [&](int x, int y) {
    if (size_changed) {
      return true;
    }
    return !(previous.at(x, y) == next.at(x, y));
  };

  for (int row = 0; row < height; ++row) {
    int column = 0;
    while (column < width) {
      const Cell& cell = next.at(column, row);
      if (cell.continuation) {
        ++column;
        continue;
      }
      const int span =
          (column + 1 < width && next.at(column + 1, row).continuation) ? 2 : 1;
      bool changed = false;
      for (int i = 0; i < span; ++i) {
        if (cell_changed(column + i, row)) {
          changed = true;
          break;
        }
      }
      if (!changed) {
        column += span;
        continue;
      }

      TextRun run;
      run.row = row;
      run.column = column;
      run.style = cell.style;
      run.text = cell.text;
      column += span;

      while (column < width) {
        const Cell& candidate = next.at(column, row);
        if (candidate.continuation) {
          ++column;
          continue;
        }
        const int candidate_span =
            (column + 1 < width && next.at(column + 1, row).continuation) ? 2
                                                                         : 1;
        bool candidate_changed = false;
        for (int i = 0; i < candidate_span; ++i) {
          if (cell_changed(column + i, row)) {
            candidate_changed = true;
            break;
          }
        }
        if (!candidate_changed || !(candidate.style == run.style)) {
          break;
        }
        run.text += candidate.text;
        column += candidate_span;
      }
      frame.runs.push_back(std::move(run));
    }
  }
  return frame;
}

}  // namespace kantoku::tui
