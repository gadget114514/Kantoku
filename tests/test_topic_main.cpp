#include <iostream>

int run_topic_tests();

int main() {
  const int failures = run_topic_tests();
  if (failures != 0) {
    std::cerr << failures << " topic test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku topic tests passed\n";
  return 0;
}
