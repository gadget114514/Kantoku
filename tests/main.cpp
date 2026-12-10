#include <iostream>

#include "test_support.h"

int run_platform_tests();
int run_json_tests();
int run_session_tests();

int main() {
  run_platform_tests();
  run_json_tests();
  run_session_tests();

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku tests passed\n";
  return 0;
}
