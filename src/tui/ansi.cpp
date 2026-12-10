#include "tui/ansi.h"

#include <string>
#include <utility>

namespace kantoku::tui::ansi {
namespace {

int foreground_code(Color color) {
  switch (color) {
    case Color::Default:
      return 0;
    case Color::Black:
      return 30;
    case Color::Red:
      return 31;
    case Color::Green:
      return 32;
    case Color::Yellow:
      return 33;
    case Color::Blue:
      return 34;
    case Color::Magenta:
      return 35;
    case Color::Cyan:
      return 36;
    case Color::White:
      return 37;
    case Color::BrightBlack:
      return 90;
    case Color::BrightRed:
      return 91;
    case Color::BrightGreen:
      return 92;
    case Color::BrightYellow:
      return 93;
    case Color::BrightBlue:
      return 94;
    case Color::BrightMagenta:
      return 95;
    case Color::BrightCyan:
      return 96;
    case Color::BrightWhite:
      return 97;
  }
  return 0;
}

int background_code(Color color) {
  const int foreground = foreground_code(color);
  if (foreground == 0) {
    return 0;
  }
  return foreground + 10;
}

}  // namespace

std::string sgr(const Style& style) {
  std::string out = "\x1b[0";
  if (style.bold) {
    out += ";1";
  }
  if (style.dim) {
    out += ";2";
  }
  if (style.italic) {
    out += ";3";
  }
  if (style.underline) {
    out += ";4";
  }
  if (style.reverse) {
    out += ";7";
  }
  const int fg = foreground_code(style.fg);
  if (fg != 0) {
    out += ";" + std::to_string(fg);
  }
  const int bg = background_code(style.bg);
  if (bg != 0) {
    out += ";" + std::to_string(bg);
  }
  out += "m";
  return out;
}

std::string cursor_position(int row, int column) {
  return "\x1b[" + std::to_string(row + 1) + ";" +
         std::to_string(column + 1) + "H";
}

std::string serialize(const DiffFrame& frame) {
  std::string out;
  Style current;
  for (const TextRun& run : frame.runs) {
    if (run.text.empty()) {
      continue;
    }
    out += cursor_position(run.row, run.column);
    if (!(run.style == current)) {
      out += sgr(run.style);
      current = run.style;
    }
    out += run.text;
  }
  if (!(current == Style{})) {
    out += "\x1b[0m";
  }
  return out;
}

std::string enter_alternate_screen() { return "\x1b[?1049h"; }
std::string leave_alternate_screen() { return "\x1b[?1049l"; }
std::string hide_cursor() { return "\x1b[?25l"; }
std::string show_cursor() { return "\x1b[?25h"; }
std::string clear_screen() { return "\x1b[2J"; }
std::string home() { return "\x1b[H"; }

}  // namespace kantoku::tui::ansi

namespace kantoku::tui {

DiffWriter::DiffWriter(WriteFn write) : write_(std::move(write)) {}

void DiffWriter::begin() {
  if (!write_) {
    return;
  }
  write_(ansi::enter_alternate_screen());
  write_(ansi::hide_cursor());
  write_(ansi::clear_screen());
  write_(ansi::home());
  previous_.reset();
  started_ = true;
}

void DiffWriter::end() {
  if (!write_ || !started_) {
    return;
  }
  write_("\x1b[0m");
  write_(ansi::show_cursor());
  write_(ansi::leave_alternate_screen());
  started_ = false;
  previous_.reset();
}

void DiffWriter::invalidate() { previous_.reset(); }

void DiffWriter::render(const ScreenBuffer& frame) {
  if (!write_) {
    return;
  }
  if (!previous_.has_value() || previous_->width() != frame.width() ||
      previous_->height() != frame.height()) {
    // After a resize (or the first frame) the old contents cannot be trusted;
    // clear and diff against a blank screen of the new size.
    write_(ansi::clear_screen());
    previous_ = ScreenBuffer(frame.width(), frame.height());
  }
  const DiffFrame diff = diff_screens(*previous_, frame);
  const std::string encoded = ansi::serialize(diff);
  if (!encoded.empty()) {
    write_(encoded);
  }
  previous_ = frame;
}

}  // namespace kantoku::tui
