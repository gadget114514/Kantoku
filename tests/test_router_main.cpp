#include <iostream>

int run_router_tests();

int main() {
  const int failures = run_router_tests();
  if (failures != 0) {
    std::cerr << failures << " router test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku router/compaction/eval tests passed\n";
  return 0;
}
