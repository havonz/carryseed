// SPDX-License-Identifier: GPL-3.0-or-later

// ikernel's handoff accounting, independent of libpthread's fast paths. BSD
// numbers from kernel/gen/trap_names.inc. Run only as an ikernel guest test.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

enum { kWait = 301, kDrop = 302, kBatch = 64, kTotal = 16384 };
static uint64_t addr[kTotal + 1];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void handoff(int call, int index) {
  int result = syscall(call, &addr[index], 0, 0, 0, 0);
  if (result < 0) perror("psynch handoff");
  assert(result == 0);
}
#pragma clang diagnostic pop

int main(void) {
  // Keep two preposted grants for one address while unrelated slots turn
  // over. The old table ran out on its 4097th distinct address.
  handoff(kDrop, kTotal);
  handoff(kDrop, kTotal);
  for (int base = 0; base < kTotal; base += kBatch) {
    for (int j = 0; j < kBatch; ++j) handoff(kDrop, base + j);
    for (int j = kBatch; j-- > 0;) handoff(kWait, base + j);
    if (base == 0) handoff(kWait, kTotal);
  }
  handoff(kWait, kTotal);
  puts("done");
  return 0;
}
