#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "tui/screen.h"

namespace kantoku::tui::ansi {

std::string sgr(const Style& style);
std::string cursor_position(int row, int column);
std::string serialize(const DiffFrame& frame);

std::string enter_alternate_screen();
std::string leave_alternate_screen();
std::string hide_cursor();
std::string show_cursor();
std::string clear_screen();
std::string home();

}  // namespace kantoku::tui::ansi

namespace kantoku::tui {

using WriteFn = std::function<void(std::string_view)>;

// Keeps the previously drawn frame and writes only the cells that changed.
class DiffWriter {
 public:
  explicit DiffWriter(WriteFn write);

  void begin();
  void end();
  void invalidate();
  void render(const ScreenBuffer& frame);
  bool has_previous() const { return previous_.has_value(); }

 private:
  WriteFn write_;
  std::optional<ScreenBuffer> previous_;
  bool started_ = false;
};

}  // namespace kantoku::tui
