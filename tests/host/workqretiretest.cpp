// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise private worker accounting without starting host pthreads.
#include <cassert>
#include <cstdio>

#include "../../kernel/threads.cpp"

int main() {
  using namespace idroid::threads;
  auto* manager = new Worker{};
  manager->port = 3;
  manager->owns_manager = true;
  g_manager_busy.store(true);
  g_workers[g_nworkers++] = manager;

  // A workloop can have the maximum unsigned id without being the manager.
  auto* loop = new Worker{};
  loop->port = 4;
  loop->serving_wl = ~0ull;
  g_workers[g_nworkers++] = loop;
  assert(!unlink_worker(0) && !unlink_worker(5));
  assert(unlink_worker(4) && g_manager_busy.load());

  for (int i = 0; i < 2 * kMaxWorkers; ++i) {
    auto* w = new Worker{};
    w->port = 6;
    w->constrained = true;
    g_workers[g_nworkers++] = w;
    ++g_constrained;
    assert(unlink_worker(6));
    assert(!unlink_worker(6));
    assert(!g_constrained && g_nworkers == 1 && g_workers[0] == manager);
  }

  g_constrained = kMaxConstrained;
  g_pending[g_npending++] = Request{1};
  g_pending[g_npending++] = Request{kFlagManager};
  g_pending[g_npending++] = Request{2};
  Request next{};
  assert(take_pending(next) && next.upcall_flags == kFlagManager);
  assert(!take_pending(next));
  --g_constrained;
  assert(take_pending(next) && next.upcall_flags == 1);
  assert(take_pending(next) && next.upcall_flags == 2);
  assert(!g_npending && unlink_worker(3));
  assert(!g_manager_busy.load() && !g_nworkers);
  puts("workqueue retirement: ok");
}
