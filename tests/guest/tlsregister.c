// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stdio.h>

// ARM's TPIDRRO_EL0 is independent of general-purpose registers. The platform
// may use x18, but overwriting it must not change a direct system-register
// read.
static uint64_t pointer(void) {
  uint64_t result;
  __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(result));
  return result;
}

static uint64_t with_scratch_register(uint64_t scratch) {
  uint64_t saved, result;
  __asm__ volatile("mov %0, x18\n"
                   "mov x18, %2\n"
                   "mrs %1, tpidrro_el0\n"
                   "mov x18, %0\n"
                   : "=&r"(saved), "=&r"(result)
                   : "r"(scratch)
                   : "memory");
  return result;
}

int main(void) {
  const uint64_t expected = pointer();
  if (!expected)
    return 1;
  for (int i = 0; i < 1000; ++i) {
    if (with_scratch_register(i ? 0x12340000 : 0) != expected) {
      puts("FAIL independent TLS register");
      return 1;
    }
  }
  puts("PASS tlsregister");
  return 0;
}
