#include "pty/vt_buffer.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

#include "pty/ecode/utf8_compat.h"

namespace kantoku::pty {
namespace {

bool same_style(const TerminalStyle& a, const TerminalStyle& b) {
  return a.fg_default == b.fg_default && a.fg_r == b.fg_r &&
         a.fg_g == b.fg_g && a.fg_b == b.fg_b &&
         a.bg_default == b.bg_default && a.bg_r == b.bg_r &&
         a.bg_g == b.bg_g && a.bg_b == b.bg_b && a.bold == b.bold &&
         a.dim == b.dim && a.italic == b.italic && a.underline == b.underline &&
         a.blink == b.blink && a.strikethrough == b.strikethrough;
}

TerminalStyle style_for(const TerminalCell& cell, const TerminalBuffer& buffer) {
  TerminalStyle style;
  TermColor fg = cell.foreground.isDefault ? buffer.defaultFgColor()
                                           : cell.foreground;
  TermColor bg = cell.background.isDefault ? buffer.defaultBgColor()
                                           : cell.background;
  bool fg_default = cell.foreground.isDefault;
  bool bg_default = cell.background.isDefault;
  if (cell.inverse) {
    std::swap(fg, bg);
    std::swap(fg_default, bg_default);
  }
  style.fg_default = fg_default;
  style.fg_r = fg.r;
  style.fg_g = fg.g;
  style.fg_b = fg.b;
  style.bg_default = bg_default;
  style.bg_r = bg.r;
  style.bg_g = bg.g;
  style.bg_b = bg.b;
  style.bold = cell.bold;
  style.dim = cell.dim;
  style.italic = cell.italic;
  style.underline = cell.underlineStyle != 0;
  style.blink = cell.blink;
  style.strikethrough = cell.strikethrough;
  return style;
}

}  // namespace

VtBuffer::VtBuffer(int columns, int rows)
    : buffer_(std::max(1, columns), std::max(1, rows)) {
  emulator_.reset(&buffer_);
  emulator_.setResponseCallback([this](const std::wstring& response) {
    if (response_callback_) {
      response_callback_(ecode_utf8::wide_to_utf8(response));
    }
  });
}

void VtBuffer::set_response_callback(
    std::function<void(std::string)> callback) {
  response_callback_ = std::move(callback);
}

void VtBuffer::feed(const std::string& data) {
  if (data.empty() && pending_utf8_.empty()) {
    return;
  }
  std::string combined = std::move(pending_utf8_);
  pending_utf8_.clear();
  combined.append(data);

  std::wstring text;
  text.reserve(combined.size());
  std::size_t index = 0;
  while (index < combined.size()) {
    const unsigned char lead =
        static_cast<unsigned char>(combined[index]);
    std::uint32_t codepoint = 0;
    std::size_t need = 0;
    std::uint32_t minimum = 0;
    if (lead < 0x80) {
      codepoint = lead;
    } else if ((lead & 0xE0) == 0xC0) {
      codepoint = lead & 0x1F;
      need = 1;
      minimum = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
      codepoint = lead & 0x0F;
      need = 2;
      minimum = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
      codepoint = lead & 0x07;
      need = 3;
      minimum = 0x10000;
    } else {
      ecode_utf8::append_wide(text, 0xFFFD);
      ++index;
      continue;
    }

    if (index + need >= combined.size()) {
      pending_utf8_ = combined.substr(index);
      break;
    }
    bool valid = true;
    for (std::size_t offset = 1; offset <= need; ++offset) {
      const unsigned char next =
          static_cast<unsigned char>(combined[index + offset]);
      if ((next & 0xC0) != 0x80) {
        valid = false;
        break;
      }
      codepoint = (codepoint << 6) | (next & 0x3F);
    }
    if (!valid || codepoint < minimum || codepoint > 0x10FFFF ||
        (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
      ecode_utf8::append_wide(text, 0xFFFD);
      ++index;
      continue;
    }
    ecode_utf8::append_wide(text, codepoint);
    index += need + 1;
  }

  if (!text.empty()) {
    emulator_.process(text);
  }
}

void VtBuffer::resize(int columns, int rows) {
  buffer_.resize(std::max(1, columns), std::max(1, rows));
}

int VtBuffer::columns() const { return buffer_.columns(); }
int VtBuffer::rows() const { return buffer_.rows(); }
int VtBuffer::cursor_row() const { return buffer_.cursorRow(); }
int VtBuffer::cursor_column() const { return buffer_.cursorColumn(); }
std::size_t VtBuffer::scrollback_count() const {
  return static_cast<std::size_t>(std::max(0, buffer_.historyLineCount()));
}

void VtBuffer::set_scrollback_limit(std::size_t limit) {
  const int capped = static_cast<int>(
      std::min<std::size_t>(std::max<std::size_t>(1, limit), 100000));
  buffer_.setMaxHistoryLines(capped);
}

std::string VtBuffer::row_text(const TerminalBuffer::Line& line) {
  std::wstring text;
  for (const auto& cell : line) {
    if (cell.wideContinuation) continue;
    text += cell.text;
  }
  while (!text.empty() &&
         (text.back() == L' ' || text.back() == L'\0')) {
    text.pop_back();
  }
  return ecode_utf8::wide_to_utf8(text);
}

std::vector<std::string> VtBuffer::visible_lines() const {
  std::vector<std::string> lines;
  const int rows = buffer_.rows();
  const int history = buffer_.historyLineCount();
  lines.reserve(static_cast<std::size_t>(std::max(0, rows)));
  for (int row = 0; row < rows; ++row) {
    lines.push_back(row_text(buffer_.lineAt(history + row)));
  }
  return lines;
}

std::vector<std::string> VtBuffer::scrollback_lines() const {
  std::vector<std::string> lines;
  const int history = buffer_.historyLineCount();
  lines.reserve(static_cast<std::size_t>(std::max(0, history)));
  for (int row = 0; row < history; ++row) {
    lines.push_back(row_text(buffer_.lineAt(row)));
  }
  return lines;
}

std::vector<TerminalStyledRun> VtBuffer::styled_row(
    int row, bool cursor_visible) const {
  std::vector<TerminalStyledRun> runs;
  const int history = buffer_.historyLineCount();
  const int columns = buffer_.columns();
  const int cursor_row = buffer_.cursorRow();
  const int cursor_column = buffer_.cursorColumn();
  const auto& line = buffer_.lineAt(history + row);
  for (int col = 0; col < columns; ++col) {
    if (col >= static_cast<int>(line.size())) break;
    const TerminalCell& cell = line[static_cast<std::size_t>(col)];
    if (cell.wideContinuation) continue;
    if (cell.imagePlaceholderIndex > 0) continue;
    TerminalStyle style = style_for(cell, buffer_);
    std::wstring cell_text = cell.text;
    if (cell_text.empty()) cell_text = L" ";
    const bool cursor =
        cursor_visible && row == cursor_row &&
        (col == cursor_column || (cell.wide && col + 1 == cursor_column));
    const std::string text = ecode_utf8::wide_to_utf8(cell_text);
    if (!cursor && !runs.empty() && !runs.back().cursor &&
        same_style(runs.back().style, style)) {
      runs.back().text += text;
    } else {
      runs.push_back(TerminalStyledRun{text, style, cursor});
    }
  }
  return runs;
}

TerminalSnapshot VtBuffer::snapshot() const {
  TerminalSnapshot result;
  result.columns = buffer_.columns();
  result.rows = buffer_.rows();
  result.cursor_row = buffer_.cursorRow();
  result.cursor_column = buffer_.cursorColumn();
  result.cursor_visible = buffer_.cursorVisible();
  result.scrollback_count = scrollback_count();
  result.visible = visible_lines();
  result.scrollback = scrollback_lines();
  result.styled_visible.reserve(
      static_cast<std::size_t>(std::max(0, result.rows)));
  for (int row = 0; row < result.rows; ++row) {
    result.styled_visible.push_back(styled_row(row, result.cursor_visible));
  }
  return result;
}

}  // namespace kantoku::pty
