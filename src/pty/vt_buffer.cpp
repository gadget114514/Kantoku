#include "pty/vt_buffer.h"

#include <algorithm>

namespace kantoku::pty {
namespace {

constexpr std::uint32_t kSpace = U' ';

bool is_csi_final(unsigned char ch) {
  return ch >= 0x40 && ch <= 0x7E;
}

std::vector<int> parse_parameters(const std::string& text) {
  std::vector<int> values;
  int current = 0;
  bool has_digits = false;
  bool saw_separator = false;
  for (char ch : text) {
    if (ch >= '0' && ch <= '9') {
      current = current * 10 + (ch - '0');
      has_digits = true;
    } else if (ch == ';') {
      values.push_back(has_digits ? current : 0);
      current = 0;
      has_digits = false;
      saw_separator = true;
    }
  }
  if (has_digits || saw_separator) {
    values.push_back(has_digits ? current : 0);
  }
  return values;
}

}  // namespace

VtBuffer::VtBuffer(int columns, int rows) {
  columns_ = std::max(1, columns);
  rows_ = std::max(1, rows);
  scroll_bottom_ = rows_ - 1;
  reset_grid();
}

void VtBuffer::reset_grid() {
  cells_.assign(static_cast<std::size_t>(columns_) * rows_, kSpace);
  cursor_row_ = 0;
  cursor_column_ = 0;
  wrap_pending_ = false;
  scroll_top_ = 0;
  scroll_bottom_ = rows_ - 1;
}

void VtBuffer::set_scrollback_limit(std::size_t limit) {
  scrollback_limit_ = limit;
  while (scrollback_.size() > scrollback_limit_) {
    scrollback_.pop_front();
  }
}

void VtBuffer::blank_row(int row) {
  if (row < 0 || row >= rows_) {
    return;
  }
  std::fill_n(cells_.begin() + static_cast<std::size_t>(row) * columns_,
              columns_, kSpace);
}

void VtBuffer::push_scrollback_row(int row) {
  if (row < 0 || row >= rows_ || scrollback_limit_ == 0) {
    return;
  }
  std::vector<std::uint32_t> line(
      cells_.begin() + static_cast<std::size_t>(row) * columns_,
      cells_.begin() + static_cast<std::size_t>(row + 1) * columns_);
  scrollback_.push_back(std::move(line));
  while (scrollback_.size() > scrollback_limit_) {
    scrollback_.pop_front();
  }
}

void VtBuffer::consume_ground(unsigned char byte) {
  if (byte == 0x1B) {
    state_ = ParserState::Escape;
    return;
  }
  if (byte == '\r') {
    cursor_column_ = 0;
    wrap_pending_ = false;
    return;
  }
  if (byte == '\n') {
    linefeed();
    return;
  }
  if (byte == '\b') {
    if (cursor_column_ > 0) {
      --cursor_column_;
    }
    wrap_pending_ = false;
    return;
  }
  if (byte == '\t') {
    const int next = ((cursor_column_ / 8) + 1) * 8;
    cursor_column_ = clamp(next, 0, columns_ - 1);
    wrap_pending_ = false;
    return;
  }
  if (byte < 0x20) {
    return;
  }
  if (utf8_remaining_ == 0) {
    if (byte < 0x80) {
      put_codepoint(byte);
    } else if ((byte & 0xE0) == 0xC0) {
      utf8_codepoint_ = byte & 0x1F;
      utf8_remaining_ = 1;
    } else if ((byte & 0xF0) == 0xE0) {
      utf8_codepoint_ = byte & 0x0F;
      utf8_remaining_ = 2;
    } else if ((byte & 0xF8) == 0xF0) {
      utf8_codepoint_ = byte & 0x07;
      utf8_remaining_ = 3;
    } else {
      put_codepoint(0xFFFD);
    }
    return;
  }
  if ((byte & 0xC0) == 0x80) {
    utf8_codepoint_ = (utf8_codepoint_ << 6) | (byte & 0x3F);
    if (--utf8_remaining_ == 0) {
      put_codepoint(utf8_codepoint_);
    }
    return;
  }
  utf8_remaining_ = 0;
  utf8_codepoint_ = 0;
  put_codepoint(0xFFFD);
  consume_ground(byte);
}

void VtBuffer::feed(const std::string& data) {
  for (unsigned char byte : data) {
    switch (state_) {
      case ParserState::Ground:
        consume_ground(byte);
        break;

      case ParserState::Escape:
        state_ = ParserState::Ground;
        switch (byte) {
          case '[':
            csi_.clear();
            state_ = ParserState::Csi;
            break;
          case ']':
          case 'P':
          case '^':
          case '_':
            state_ = ParserState::String;
            break;
          case '7':
            save_cursor();
            break;
          case '8':
            restore_cursor();
            break;
          case 'D':
            linefeed();
            break;
          case 'M':
            reverse_index();
            break;
          case 'E':
            cursor_column_ = 0;
            wrap_pending_ = false;
            linefeed();
            break;
          default:
            break;
        }
        break;

      case ParserState::Csi:
        if (is_csi_final(byte)) {
          state_ = ParserState::Ground;
          execute_csi(static_cast<char>(byte));
        } else if (byte == 0x1B) {
          state_ = ParserState::Escape;
        } else if (byte >= 0x20 && byte <= 0x3F) {
          csi_.push_back(static_cast<char>(byte));
        }
        break;

      case ParserState::String:
        if (byte == 0x07) {
          state_ = ParserState::Ground;
        } else if (byte == 0x1B) {
          state_ = ParserState::StringEscape;
        }
        break;

      case ParserState::StringEscape:
        if (byte == '\\') {
          state_ = ParserState::Ground;
        } else {
          state_ = ParserState::String;
        }
        break;
    }
  }
}

void VtBuffer::put_codepoint(std::uint32_t codepoint) {
  if (wrap_pending_) {
    wrap_pending_ = false;
    cursor_column_ = 0;
    linefeed();
  }
  cells_[index(cursor_row_, cursor_column_)] = codepoint;
  if (cursor_column_ + 1 >= columns_) {
    wrap_pending_ = true;
  } else {
    ++cursor_column_;
  }
}

void VtBuffer::linefeed() {
  wrap_pending_ = false;
  if (cursor_row_ == scroll_bottom_) {
    scroll_up(1);
  } else if (cursor_row_ < rows_ - 1) {
    ++cursor_row_;
  }
}

void VtBuffer::reverse_index() {
  wrap_pending_ = false;
  if (cursor_row_ == scroll_top_) {
    scroll_down(1);
  } else if (cursor_row_ > 0) {
    --cursor_row_;
  }
}

void VtBuffer::scroll_up(int count) {
  for (int step = 0; step < count; ++step) {
    if (scroll_top_ == 0 && scroll_bottom_ == rows_ - 1) {
      push_scrollback_row(scroll_top_);
    }
    for (int row = scroll_top_; row < scroll_bottom_; ++row) {
      std::copy_n(cells_.begin() + static_cast<std::size_t>(row + 1) * columns_,
                  columns_,
                  cells_.begin() + static_cast<std::size_t>(row) * columns_);
    }
    blank_row(scroll_bottom_);
  }
}

void VtBuffer::scroll_down(int count) {
  for (int step = 0; step < count; ++step) {
    for (int row = scroll_bottom_; row > scroll_top_; --row) {
      std::copy_n(cells_.begin() + static_cast<std::size_t>(row - 1) * columns_,
                  columns_,
                  cells_.begin() + static_cast<std::size_t>(row) * columns_);
    }
    blank_row(scroll_top_);
  }
}

void VtBuffer::execute_csi(char final_byte) {
  const std::vector<int> params = parse_parameters(csi_);
  const int count = static_cast<int>(params.size());
  auto argument = [&](int position, int fallback) {
    if (position < count && params[static_cast<std::size_t>(position)] > 0) {
      return params[static_cast<std::size_t>(position)];
    }
    return fallback;
  };
  auto raw = [&](int position, int fallback) {
    if (position < count) {
      return params[static_cast<std::size_t>(position)];
    }
    return fallback;
  };

  switch (final_byte) {
    case 'A':
      cursor_row_ = clamp(cursor_row_ - argument(0, 1), 0, rows_ - 1);
      wrap_pending_ = false;
      break;
    case 'B':
      cursor_row_ = clamp(cursor_row_ + argument(0, 1), 0, rows_ - 1);
      wrap_pending_ = false;
      break;
    case 'C':
      cursor_column_ =
          clamp(cursor_column_ + argument(0, 1), 0, columns_ - 1);
      wrap_pending_ = false;
      break;
    case 'D':
      cursor_column_ =
          clamp(cursor_column_ - argument(0, 1), 0, columns_ - 1);
      wrap_pending_ = false;
      break;
    case 'E': {
      cursor_row_ = clamp(cursor_row_ + argument(0, 1), 0, rows_ - 1);
      cursor_column_ = 0;
      wrap_pending_ = false;
      break;
    }
    case 'F': {
      cursor_row_ = clamp(cursor_row_ - argument(0, 1), 0, rows_ - 1);
      cursor_column_ = 0;
      wrap_pending_ = false;
      break;
    }
    case 'G':
    case '`':
      cursor_column_ = clamp(argument(0, 1) - 1, 0, columns_ - 1);
      wrap_pending_ = false;
      break;
    case 'd':
      cursor_row_ = clamp(argument(0, 1) - 1, 0, rows_ - 1);
      wrap_pending_ = false;
      break;
    case 'H':
    case 'f': {
      cursor_row_ = clamp(argument(0, 1) - 1, 0, rows_ - 1);
      cursor_column_ = clamp(argument(1, 1) - 1, 0, columns_ - 1);
      wrap_pending_ = false;
      break;
    }
    case 'J':
      erase_display(raw(0, 0));
      break;
    case 'K':
      erase_line(raw(0, 0));
      break;
    case 'L':
      insert_lines(argument(0, 1));
      break;
    case 'M':
      delete_lines(argument(0, 1));
      break;
    case 'P':
      delete_chars(argument(0, 1));
      break;
    case '@':
      insert_chars(argument(0, 1));
      break;
    case 'X':
      erase_chars(argument(0, 1));
      break;
    case 'S':
      scroll_up(argument(0, 1));
      break;
    case 'T':
      scroll_down(argument(0, 1));
      break;
    case 'r': {
      int top = argument(0, 1);
      int bottom = argument(1, rows_);
      top = clamp(top, 1, rows_);
      bottom = clamp(bottom, 1, rows_);
      if (top < bottom) {
        scroll_top_ = top - 1;
        scroll_bottom_ = bottom - 1;
        cursor_row_ = scroll_top_;
        cursor_column_ = 0;
        wrap_pending_ = false;
      }
      break;
    }
    case 's':
      save_cursor();
      break;
    case 'u':
      restore_cursor();
      break;
    default:
      break;
  }
}

void VtBuffer::erase_display(int mode) {
  if (mode == 2 || mode == 3) {
    for (int row = 0; row < rows_; ++row) {
      blank_row(row);
    }
    if (mode == 3) {
      scrollback_.clear();
    }
    wrap_pending_ = false;
    return;
  }
  if (mode == 0) {
    erase_line(0);
    for (int row = cursor_row_ + 1; row < rows_; ++row) {
      blank_row(row);
    }
  } else if (mode == 1) {
    for (int row = 0; row < cursor_row_; ++row) {
      blank_row(row);
    }
    erase_line(1);
  }
  wrap_pending_ = false;
}

void VtBuffer::erase_line(int mode) {
  if (mode == 2) {
    blank_row(cursor_row_);
  } else if (mode == 0) {
    std::fill(cells_.begin() + index(cursor_row_, cursor_column_),
              cells_.begin() + index(cursor_row_, columns_), kSpace);
  } else if (mode == 1) {
    std::fill(cells_.begin() + index(cursor_row_, 0),
              cells_.begin() + index(cursor_row_, cursor_column_ + 1), kSpace);
  }
  wrap_pending_ = false;
}

void VtBuffer::insert_lines(int count) {
  count = std::min(count, scroll_bottom_ - cursor_row_ + 1);
  for (int step = 0; step < count; ++step) {
    for (int row = scroll_bottom_; row > cursor_row_; --row) {
      std::copy_n(cells_.begin() + static_cast<std::size_t>(row - 1) * columns_,
                  columns_,
                  cells_.begin() + static_cast<std::size_t>(row) * columns_);
    }
    blank_row(cursor_row_);
  }
  cursor_column_ = 0;
  wrap_pending_ = false;
}

void VtBuffer::delete_lines(int count) {
  count = std::min(count, scroll_bottom_ - cursor_row_ + 1);
  for (int step = 0; step < count; ++step) {
    for (int row = cursor_row_; row < scroll_bottom_; ++row) {
      std::copy_n(cells_.begin() + static_cast<std::size_t>(row + 1) * columns_,
                  columns_,
                  cells_.begin() + static_cast<std::size_t>(row) * columns_);
    }
    blank_row(scroll_bottom_);
  }
  cursor_column_ = 0;
  wrap_pending_ = false;
}

void VtBuffer::insert_chars(int count) {
  count = std::min(count, columns_ - cursor_column_);
  for (int column = columns_ - 1; column >= cursor_column_ + count; --column) {
    cells_[index(cursor_row_, column)] =
        cells_[index(cursor_row_, column - count)];
  }
  for (int column = cursor_column_; column < cursor_column_ + count; ++column) {
    cells_[index(cursor_row_, column)] = kSpace;
  }
  wrap_pending_ = false;
}

void VtBuffer::delete_chars(int count) {
  count = std::min(count, columns_ - cursor_column_);
  for (int column = cursor_column_; column < columns_ - count; ++column) {
    cells_[index(cursor_row_, column)] =
        cells_[index(cursor_row_, column + count)];
  }
  for (int column = columns_ - count; column < columns_; ++column) {
    cells_[index(cursor_row_, column)] = kSpace;
  }
  wrap_pending_ = false;
}

void VtBuffer::erase_chars(int count) {
  count = std::min(count, columns_ - cursor_column_);
  for (int column = cursor_column_; column < cursor_column_ + count; ++column) {
    cells_[index(cursor_row_, column)] = kSpace;
  }
  wrap_pending_ = false;
}

void VtBuffer::save_cursor() {
  saved_row_ = cursor_row_;
  saved_column_ = cursor_column_;
  saved_wrap_ = wrap_pending_;
}

void VtBuffer::restore_cursor() {
  cursor_row_ = clamp(saved_row_, 0, rows_ - 1);
  cursor_column_ = clamp(saved_column_, 0, columns_ - 1);
  wrap_pending_ = saved_wrap_;
}

void VtBuffer::resize(int columns, int rows) {
  columns = std::max(1, columns);
  rows = std::max(1, rows);
  if (columns == columns_ && rows == rows_) {
    return;
  }

  if (rows < rows_) {
    const int drop = rows_ - rows;
    for (int step = 0; step < drop; ++step) {
      push_scrollback_row(0);
      cells_.erase(cells_.begin(),
                   cells_.begin() + static_cast<std::size_t>(columns_));
      --rows_;
    }
  } else if (rows > rows_) {
    const std::size_t new_size =
        static_cast<std::size_t>(columns_) * rows;
    cells_.resize(new_size, kSpace);
    rows_ = rows;
  }

  if (columns != columns_) {
    std::vector<std::uint32_t> resized(
        static_cast<std::size_t>(columns) * rows_, kSpace);
    const int copy_columns = std::min(columns, columns_);
    for (int row = 0; row < rows_; ++row) {
      for (int column = 0; column < copy_columns; ++column) {
        resized[static_cast<std::size_t>(row) * columns + column] =
            cells_[static_cast<std::size_t>(row) * columns_ + column];
      }
    }
    cells_.swap(resized);
    columns_ = columns;
  }

  cursor_row_ = clamp(cursor_row_, 0, rows_ - 1);
  cursor_column_ = clamp(cursor_column_, 0, columns_ - 1);
  scroll_top_ = 0;
  scroll_bottom_ = rows_ - 1;
  wrap_pending_ = false;
}

std::string VtBuffer::line_text(const std::vector<std::uint32_t>& line) const {
  std::size_t length = line.size();
  while (length > 0 && line[length - 1] == kSpace) {
    --length;
  }
  std::string out;
  out.reserve(length * 3);
  for (std::size_t i = 0; i < length; ++i) {
    std::uint32_t codepoint = line[i];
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
  }
  return out;
}

std::string VtBuffer::row_text(int row, bool trim) const {
  if (row < 0 || row >= rows_) {
    return {};
  }
  std::vector<std::uint32_t> line(
      cells_.begin() + static_cast<std::size_t>(row) * columns_,
      cells_.begin() + static_cast<std::size_t>(row + 1) * columns_);
  if (!trim) {
    std::string out;
    out.reserve(line.size() * 3);
    for (std::uint32_t codepoint : line) {
      out += line_text({codepoint});
    }
    return out;
  }
  return line_text(line);
}

std::vector<std::string> VtBuffer::visible_lines() const {
  std::vector<std::string> lines;
  lines.reserve(rows_);
  for (int row = 0; row < rows_; ++row) {
    lines.push_back(row_text(row, true));
  }
  return lines;
}

std::vector<std::string> VtBuffer::scrollback_lines() const {
  std::vector<std::string> lines;
  lines.reserve(scrollback_.size());
  for (const auto& line : scrollback_) {
    lines.push_back(line_text(line));
  }
  return lines;
}

TerminalSnapshot VtBuffer::snapshot() const {
  TerminalSnapshot result;
  result.columns = columns_;
  result.rows = rows_;
  result.cursor_row = cursor_row_;
  result.cursor_column = cursor_column_;
  result.scrollback_count = scrollback_.size();
  result.visible = visible_lines();
  result.scrollback = scrollback_lines();
  return result;
}

}  // namespace kantoku::pty
