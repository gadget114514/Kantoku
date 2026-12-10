#pragma once

#include "tui/app.h"
#include "tui/screen.h"

namespace kantoku::tui {

class TuiRenderer {
 public:
  ScreenBuffer render(const TuiApp& app) const;
};

}  // namespace kantoku::tui
