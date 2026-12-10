#include "test_support.h"

int run_tui_tests();

int main() {
  run_tui_tests();
  return kantoku_test::failures() == 0 ? 0 : 1;
}
