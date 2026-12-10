#include "test_support.h"

// The task suite registers itself during static initialization (see
// test_task.cpp) so it can share the common runner.  This dedicated entry
// point simply reports the accumulated result.
int main() {
  return kantoku_test::failures() == 0 ? 0 : 1;
}
