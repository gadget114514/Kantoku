#pragma once

#include <cstdlib>
#include <iostream>

namespace kantoku_test {

inline int& failures() {
  static int count = 0;
  return count;
}

// Portable environment mutation: an empty value removes the variable.
inline int set_env(const char* name, const char* value) {
#ifdef _WIN32
  return _putenv_s(name, value);
#else
  if (value == nullptr || *value == '\0') {
    return unsetenv(name);
  }
  return setenv(name, value, 1);
#endif
}

}  // namespace kantoku_test

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond \
                << "\n";                                               \
      ++::kantoku_test::failures();                                     \
    }                                                                   \
  } while (0)

#define CHECK_EQ(actual, expected)                                        \
  do {                                                                    \
    const auto& actual_value = (actual);                                  \
    const auto& expected_value = (expected);                              \
    if (!(actual_value == expected_value)) {                              \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #actual \
                << " != " #expected << "\n";                             \
      ++::kantoku_test::failures();                                       \
    }                                                                     \
  } while (0)
