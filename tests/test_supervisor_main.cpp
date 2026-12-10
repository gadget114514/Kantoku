#include "test_support.h"

// The supervisor suite registers itself during static initialization (see
// test_supervisor.cpp).  This entry point reports the accumulated result.
int main() {
  return kantoku_test::failures() == 0 ? 0 : 1;
}
