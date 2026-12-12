#include <iostream>

int run_harness_tests();

int main() {
  const int failures = run_harness_tests();
  if (failures != 0) {
    std::cerr << failures << " harness test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku harness tests passed\n";
  return 0;
}
