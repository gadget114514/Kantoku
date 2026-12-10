#include <iostream>

int run_agent_tests();

int main() {
  const int failures = run_agent_tests();
  if (failures != 0) {
    std::cerr << failures << " agent test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku agent tests passed\n";
  return 0;
}
