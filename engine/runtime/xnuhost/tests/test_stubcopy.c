// SPDX-License-Identifier: MIT
// xs_copy_state's aarch64 path (the ldp/stp block of stub/stub_abi.h), built for arm64 and run under qemu-aarch64 (make check-stubcopy).
// The portable path is tested by test_xnuhost.c with the same checks (stubcopy_checks.h).
#include <stdio.h>

static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#include "stubcopy_checks.h"

int main(void)
{
  test_stubcopy_boundaries();
  test_stubcopy_guard_pages();
  printf("stubcopy: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
