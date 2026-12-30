// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"

#include <linux/futex.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <new>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>

#include "darwin.h"
#include "log.h"
#include "signals.h"
#include "vm.h"
#include "ipc.h"
#include "lock.h"
#include "kevent.h"


namespace idroid::threads {

Registration g_reg;

namespace {

long futex(void* addr, int op, int val, const struct timespec* ts = nullptr) {
  return futex_call(addr, op, val, ts);
}

// Guest pthreads and workqueue workers share this gate. Host-only helpers
// never enter the guest and must remain outside the exec barrier.
std::atomic<int> g_starting{0};
bool g_executing = false;  // protected by g_wq_lock
thread_local sigjmp_buf g_thread_exit;

struct Worker;
struct Start {
  GuestRegs regs;
  uint32_t port;
  uint32_t kevent_flags = 0;  // workqueue start: registers are built on the new thread
  Worker* worker = nullptr;
  uint32_t sigmask = 0;       // creator's Darwin signal mask (0 for workqueue threads)
  int32_t* ready = nullptr;   // PTHREAD_START_SUSPENDED: set to 1 once thread_resume can find the thread
};
void park_until_request(Worker* w);
bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r);

void* host_thread_main(void* arg) {
  Start s = *static_cast<Start*>(arg);
  delete static_cast<Start*>(arg);
  ThreadHost* th = thread_prepare();
  // Guest stacks disappear at exec. Return through the original host stack
  // so libpthread can release a detached thread and its TLS normally.
  if (sigsetjmp(g_thread_exit, 1)) {
    thread_retire();
    return nullptr;
  }
  g_starting.fetch_sub(1, std::memory_order_release);
  prctl(PR_SET_NAME, "", 0, 0, 0);  // a guest thread has no name until it gives itself one
  guest_signals_set_mask(th, s.sigmask);
  th->thread_port = s.port;
  ILOG(kTrap, "  thread port %#x is host tid %d", s.port, th->host_tid);
  // XNU writes the thread's port into its TSD slot along with the TSD base.
  auto set_port_slot = [&](const GuestRegs& r) {
    *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = s.port;
  };
  if (s.worker) {
    // A new workqueue thread: build its upcall here, where waiting is allowed.
    bool first = true;
    while (!wq_start_regs(s.worker, s.kevent_flags, &s.regs)) {
      park_until_request(s.worker);
      first = false;
      s.kevent_flags = 0;
    }
    (void)first;
  }
  th->tsd = s.regs.x18;
  set_port_slot(s.regs);
  if (s.ready) {
    // pthread_create_suspended_np: the creator sets the thread up and thread_resume's it. The
    // count is up before the creator learns of the thread, so its thread_resume finds it. A thread
    // the live table has no room for cannot be found, so it could never be resumed: it starts at
    // once (as every thread did before), rather than wait for ever.
    const bool hold = thread_registered(th);
    if (hold) __atomic_store_n(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(s.ready, 1, __ATOMIC_SEQ_CST);
    futex(s.ready, FUTEX_WAKE_PRIVATE, 1);  // (the creator's: not touched again)
    for (int32_t c; hold && (c = __atomic_load_n(&th->suspend_count, __ATOMIC_SEQ_CST)) > 0 && !exec_stop_requested();)
      futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
  }
  if (exec_stop_requested()) exit_for_exec();
  idroid_enter_guest_regs(&s.regs.x[0]);
}

// ---- workqueue ------------------------------------------------------------------

constexpr uint64_t kWqStackSize = 512 * 1024;
constexpr uint64_t kPthreadTOffset = 12 * 1024;

struct Request {
  uint32_t upcall_flags;  // priority and overcommit bits; KEVENT for event delivery
  uint64_t wl_id = 0;     // WORKLOOP: the workloop to serve
};
constexpr uint32_t kFlagWorkloop = 0x00400000;  // WQ_FLAG_THREAD_WORKLOOP
constexpr uint32_t kFlagKevent = 0x00080000;
constexpr uint32_t kFlagManager = 0x00100000;  // WQ_FLAG_THREAD_EVENT_MANAGER
constexpr uint64_t kKeventListLen = 16, kKevSize = 72, kKeventDataSize = 32 * 1024;
std::atomic<bool> g_kevent_requested[2];  // [0] normal, [1] manager
std::atomic<bool> g_manager_busy{false};  // one event manager thread at a time

struct Worker {
  uint64_t stack_base;  // guard page at stack_base
  uint32_t port;
  std::atomic<int> wake{0};
  Request req{};
  Worker* next_idle = nullptr;
  uint64_t serving_wl = 0;
  bool owns_manager = false;
  bool constrained = false;  // counted in g_constrained while it runs its request
};

Lock g_wq_lock;
Worker* g_idle = nullptr;
constexpr int kMaxWorkers = 4096;
Worker* g_workers[kMaxWorkers];
int g_nworkers = 0;

// XNU's admission: constrained requests (neither overcommit nor event delivery) run on
// at most wq_max_constrained_threads (WORKQUEUE_MAXTHREADS / 8) threads, blocked ones
// included; the rest wait until one of those threads returns. Without the bound a work
// item that keeps re-queueing itself while others block starts a thread each time.
constexpr int kMaxConstrained = 64;
constexpr int kMaxThreads = 512;  // WORKQUEUE_MAXTHREADS
int g_constrained = 0;
constexpr int kMaxPending = 1024;
Request g_pending[kMaxPending];
int g_npending = 0;

bool is_constrained(const Request& rq) {
  return !(rq.upcall_flags & (0x00010000 /*OVERCOMMIT*/ | kFlagKevent | kFlagWorkloop | kFlagManager));
}

uint32_t upcall_from_priority(uint64_t pp) {
  uint32_t qos_bits = static_cast<uint32_t>((pp >> 8) & 0x3fff);
  uint32_t qos = qos_bits ? static_cast<uint32_t>(__builtin_ctz(qos_bits)) + 1 : 4;  // default
  uint32_t f = 0x00040000 /*NEWSPI*/ | 0x00004000 /*PRIO_QOS*/ | (qos & 0xfff);
  if (pp & 0x80000000ull) f |= 0x00010000;  // OVERCOMMIT
  // The cooperative pool (Swift concurrency): the worker must come up marked as such,
  // or libdispatch drains the ordinary root queue of that QoS and the tasks never run.
  if (pp & 0x08000000ull) f |= 0x01000000;  // _PTHREAD_PRIORITY_COOPERATIVE_FLAG -> WQ_FLAG_THREAD_COOPERATIVE
  return f;
}

// Registers for entering _pthread_wqthread on a worker's stack. For a KEVENT upcall the
// events go below the pthread_t, their message data below them (xnu's layout), and
// `changes` (from THREAD_KEVENT_RETURN) are applied first. Returns false when a KEVENT
// upcall finds nothing to deliver.
bool wq_regs(Worker& w, uint32_t flags, bool reuse, GuestRegs* out, uint64_t changes = 0,
             int nchanges = 0) {
  uint64_t self = w.stack_base + kWqStackSize + vm::kPage + kPthreadTOffset;
  GuestRegs r{};
  r.pc = g_reg.wqthread;
  r.x[0] = self;
  r.x[1] = w.port;
  r.x[2] = w.stack_base + vm::kPage;  // stack bottom (above the guard)
  r.x[3] = 0;
  r.x[5] = 0;
  r.sp = self & ~15ull;
  if (flags & kFlagWorkloop) {
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize - 16;
    uint64_t left = 0;
    uint64_t id = w.serving_wl ? w.serving_wl : w.req.wl_id;
    int n = kevent::workloop_collect(id, changes, nchanges, list, data, kKeventDataSize, &left,
                                     reuse && w.serving_wl == id, w.port);
    if (n <= 0) {
      w.serving_wl = 0;
      return false;
    }
    w.serving_wl = id;
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (flags & kFlagKevent) {
    bool manager = flags & kFlagManager;
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize;
    uint64_t left = 0;
    int n;
    if (manager) {
      // The event manager is exclusive. The thread that holds it
      // keeps it until a collection finds nothing; others deliver nothing.
      if (!w.owns_manager) {
        bool expected = false;
        if (!g_manager_busy.compare_exchange_strong(expected, true)) {
          // The busy manager rescans when it finishes; this request is spent (left set,
          // it would swallow every later manager request).
          g_kevent_requested[1].store(false);
          return false;
        }
      }
      w.owns_manager = true;
      g_kevent_requested[1].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, true);
      if (n <= 0) {
        w.owns_manager = false;
        g_manager_busy.store(false);
        if (kevent::workq_pending(true)) kevent_request(true);
        return false;
      }
    } else {
      g_kevent_requested[0].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, false);
      if (kevent::workq_pending(false)) kevent_request(false);
      if (n <= 0) return false;
    }
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (nchanges) {
    kevent::workq_apply(changes, nchanges);
  }
  r.x[4] = flags | 0x00200000 /*TSD_BASE_SET*/ | (reuse ? 0x00020000 /*REUSE*/ : 0);
  r.x18 = self + g_reg.tsd_offset;
  *out = r;
  return true;
}

Worker* new_worker() {
  uint64_t size = kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size;
  uint64_t base = 0x170000000ull;
  if (g_nworkers >= kMaxWorkers) return nullptr;
  if (vm::map_anon(&base, size, 0, 1 /*ANYWHERE*/, 3) != 0) return nullptr;
  vm::protect(base, vm::kPage, 0);  // guard
  auto* w = new Worker;
  w->stack_base = base;
  w->port = ipc::kobject_port(mig::Kobj::kThread, 0);
  g_workers[g_nworkers++] = w;
  return w;
}

// Called with g_wq_lock held, so exec cannot close the gate between
// the check and reserving a place for the new thread.
bool start_thread(Start* s) {
  if (g_executing) {
    delete s;
    return false;
  }
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  g_starting.fetch_add(1, std::memory_order_relaxed);
  int err = create_host_thread(&t, &attr, host_thread_main, s, false);
  pthread_attr_destroy(&attr);
  if (!err) return true;
  g_starting.fetch_sub(1, std::memory_order_release);
  delete s;
  return false;
}

// Called with g_wq_lock held: hands the request to an idle worker or starts one.
void start_worker(const Request& rq) {
  if (g_executing) return;
  bool constrained = is_constrained(rq);
  if (constrained && g_constrained >= kMaxConstrained) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    else logf("ikernel: workqueue: constrained request dropped (queue full)");
    return;
  }
  if (!g_idle && g_nworkers - (g_idle ? 1 : 0) >= kMaxThreads) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    return;
  }
  if (constrained) ++g_constrained;
  if (Worker* w = g_idle) {
    g_idle = w->next_idle;
    w->constrained = constrained;
    w->req = rq;
    w->wake.store(1, std::memory_order_release);
    futex(&w->wake, FUTEX_WAKE_PRIVATE, 1);
    return;
  }
  Worker* w = new_worker();
  if (!w) {
    if (constrained) --g_constrained;
    logf("ikernel: workqueue: no worker available");
    return;
  }
  auto* s = new Start{{}, w->port};
  s->kevent_flags = rq.upcall_flags;
  s->worker = w;
  w->constrained = constrained;
  w->req = rq;
  if (!start_thread(s)) {
    if (constrained) --g_constrained;
    --g_nworkers;
    ipc::kobject_destroy(w->port);
    ipc::port_deallocate(w->port);
    vm::deallocate(w->stack_base, kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size);
    delete w;
    logf("ikernel: workqueue: thread failed");
    return;
  }
  ILOG(kTrap, "  workq: new worker port %#x flags %#x", w->port, rq.upcall_flags);
}

Worker* worker_of(uint32_t port) {
  Hold h(g_wq_lock);
  for (int i = 0; i < g_nworkers; ++i)
    if (g_workers[i]->port == port) return g_workers[i];
  return nullptr;
}

// Under g_wq_lock. Preserve FIFO order among requests eligible for admission.
bool take_pending(Request& out) {
  for (int i = 0; i < g_npending; ++i) {
    if (is_constrained(g_pending[i]) && g_constrained >= kMaxConstrained) continue;
    out = g_pending[i];
    for (int k = i + 1; k < g_npending; ++k) g_pending[k - 1] = g_pending[k];
    --g_npending;
    return true;
  }
  return false;
}

// A worker may exit via bsdthread_terminate instead of returning to the pool.
// Only the running worker itself can retire. Its port must still be live.
// Called with g_wq_lock held.
bool unlink_worker(uint32_t port) {
  if (!port) return false;
  for (int i = 0; i < g_nworkers; ++i) {
    Worker* w = g_workers[i];
    if (w->port != port) continue;
    g_workers[i] = g_workers[--g_nworkers];
    g_workers[g_nworkers] = nullptr;
    if (w->constrained) --g_constrained;
    if (w->owns_manager) g_manager_busy.store(false);
    delete w;
    return true;
  }
  return false;
}

void worker_exit(uint32_t port) {
  {
    Hold h(g_wq_lock);
    // During exec, retire the worker but leave requests alone. The old
    // pool is discarded only after all peers have stopped.
    if (!unlink_worker(port) || g_executing) return;
    Request next{};
    if (take_pending(next)) start_worker(next);
  }
  // kevent may take the workqueue lock when delivering a manager event.
  if (!g_manager_busy.load() && kevent::workq_pending(true)) kevent_request(true);
}

// Blocks until start_worker hands this worker a request (w->req).
void park_until_request(Worker* w) {
  {
    Hold h(g_wq_lock);
    if (w->constrained) {
      --g_constrained;
      w->constrained = false;
    }
    if (take_pending(w->req)) {
      w->constrained = is_constrained(w->req);
      if (w->constrained) ++g_constrained;
      return;
    }
    w->wake.store(0);
    w->next_idle = g_idle;
    g_idle = w;
  }
  while (w->wake.load(std::memory_order_acquire) == 0) {
    if (exec_stop_requested()) exit_for_exec();
    futex(&w->wake, FUTEX_WAIT_PRIVATE, 0);
  }
}

bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r) {
  if (!flags) flags = w->req.upcall_flags;
  return wq_regs(*w, flags, false, r);
}

void restart(trap::Ctx& c, const GuestRegs& r) {
  auto& m = c.uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = 0;
  for (int i = 0; i < 8; ++i) m.regs[i] = r.x[i];
  m.regs[18] = r.x18;
  m.sp = r.sp;
  m.pc = r.pc;
  c.th->tsd = r.x18;
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = c.th->thread_port;
}

// WQOPS_THREAD_RETURN / THREAD_KEVENT_RETURN: apply returned changes, deliver more
// events at once if there are some, else park until a request arrives and restart
// _pthread_wqthread with REUSE by rewriting the saved context.
void park_worker(trap::Ctx& c, uint64_t changes, int nchanges, bool kevent_thread, bool workloop = false) {
  Worker* w = worker_of(c.th->thread_port);
  if (!w) fatal("workqueue: unknown worker %#x", c.th->thread_port);
  GuestRegs r;
  if (workloop) {
    // Same workloop again if it still has work (its changes applied first).
    if (wq_regs(*w, w->req.upcall_flags | kFlagWorkloop | kFlagKevent, true, &r, changes, nchanges)) {
      restart(c, r);
      return;
    }
    w->serving_wl = 0;
    while (true) {
      park_until_request(w);
      if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
    }
    restart(c, r);
    return;
  }
  if (kevent_thread && wq_regs(*w, w->req.upcall_flags | kFlagKevent, true, &r, changes, nchanges)) {
    // more events of the same kind: deliver at once
    restart(c, r);
    return;
  }
  if (!kevent_thread && nchanges) {
    GuestRegs ignored;
    wq_regs(*w, 0, true, &ignored, changes, nchanges);
  }
  while (true) {
    park_until_request(w);
    if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
  }
  restart(c, r);
}

}  // namespace

void workloop_request(uint64_t id, int32_t qos) {
  // Called with the kevent lock held; one request per idle workloop (it is marked as
  // being served when a thread collects it).
  uint32_t q = 4;
  uint32_t qos_bits = static_cast<uint32_t>((static_cast<uint32_t>(qos) >> 8) & 0x3fff);
  if (qos_bits) q = static_cast<uint32_t>(__builtin_ctz(qos_bits)) + 1;
  ILOG(kTrap, "  workq: workloop %#llx request qos %u", (unsigned long long)id, q);
  Hold h(g_wq_lock);
  Request rq{0x00040000 | 0x00004000 | q | kFlagKevent | kFlagWorkloop, id};
  start_worker(rq);
}

static void forget_workers() {
  g_idle = nullptr;
  g_nworkers = 0;
  g_constrained = 0;
  g_npending = 0;
  g_kevent_requested[0].store(false);
  g_kevent_requested[1].store(false);
  g_manager_busy.store(false);  // The parent's event manager cannot collect for the child.
}

void reset_after_fork() {
  new (&g_wq_lock) Lock();
  g_executing = false;
  g_starting.store(0);
  forget_workers();
  threads_retired_reset();
}

bool kill_others() {
  {
    Hold h(g_wq_lock);
    if (g_executing) return false;
    g_executing = true;
  }
  // A successful pthread_create may not have reached thread_prepare yet.
  // Never wait while holding the workqueue lock needed by a departing worker.
  while (g_starting.load(std::memory_order_acquire)) sched_yield();
  if (!stop_exec_peers()) {
    Hold h(g_wq_lock);
    g_executing = false;
    return false;
  }
  Hold h(g_wq_lock);
  for (int i = 0; i < g_nworkers; ++i) delete g_workers[i];
  forget_workers();
  g_reg = {};
  return true;
}

void finish_exec() {
  Hold h(g_wq_lock);
  g_executing = false;
}

[[noreturn]] void exit_for_exec() {
  if (gettid() != getpid()) siglongjmp(g_thread_exit, 1);
  // A worker can exec while the Linux leader is still in the old program.
  // As in bsdthread_terminate, keep the leader out of zombie state in /proc.
  sigset_t all;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, nullptr);
  prctl(PR_SET_NAME, kHostThreadName, 0, 0, 0);
  thread_retire();
  for (;;) pause();
}

void kevent_request(bool manager) {
  if (manager && g_manager_busy.load()) return;  // the busy manager collects on return
  bool expected = false;
  if (!g_kevent_requested[manager].compare_exchange_strong(expected, true)) return;
  ILOG(kTrap, "  workq: kevent request%s", manager ? " (manager)" : "");
  Hold h(g_wq_lock);
  // The manager thread carries no QoS; a kevent thread runs at default QoS (4).
  start_worker(Request{manager ? (0x00040000 | kFlagKevent | kFlagManager)
                               : (0x00040000 | 0x00004000 | 4 | kFlagKevent)});
}

static bool spawn(const GuestRegs& r, uint32_t port, bool suspended) {
  auto* s = new Start{r, port};
  // Only a suspended start is waited for: the caller's thread_resume has to find the thread.
  int32_t ready = 0;
  if (suspended) s->ready = &ready;
  if (ThreadHost* cur = current_thread()) s->sigmask = cur->guest_sigmask;
  {
    Hold h(g_wq_lock);
    if (!start_thread(s)) return false;
  }
  while (suspended && __atomic_load_n(&ready, __ATOMIC_SEQ_CST) == 0)
    futex(&ready, FUTEX_WAIT_PRIVATE, 0);
  return true;
}

// bsdthread_create(func, func_arg, stack, pthread, flags)
trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a) {
  uint32_t flags = static_cast<uint32_t>(a[4]);
  if (!(flags & 0x01000000)) return trap::Sys::fail(darwin::EINVAL_);  // PTHREAD_START_CUSTOM
  const bool suspended = flags & 0x20000000u;                          // PTHREAD_START_SUSPENDED
  flags &= ~0x20000000u;
  flags |= 0x10000000;                                                 // TSD_BASE_SET
  uint32_t port = ipc::kobject_port(mig::Kobj::kThread, 0);
  GuestRegs r{};
  r.pc = g_reg.thread_start;
  r.x[0] = a[3];  // pthread_t
  r.x[1] = port;
  r.x[2] = a[0];  // func
  r.x[3] = a[1];  // arg
  r.x[4] = a[2];  // stack
  r.x[5] = flags;
  r.sp = a[2];
  r.x18 = a[3] + g_reg.tsd_offset;
  // The port is in the new thread's TSD before the call returns: pthread_join reads it
  // to tell a running thread from an exited one.
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = port;
  if (!spawn(r, port, suspended)) {
    ipc::kobject_destroy(port);
    ipc::port_deallocate(port);
    return trap::Sys::fail(darwin::EAGAIN_);
  }
  ILOG(kTrap, "  bsdthread_create: port %#x pthread %#llx sig %#llx flags %#x", port,
       (unsigned long long)a[3], (unsigned long long)*reinterpret_cast<uint64_t*>(a[3]), flags);
  return trap::Sys::ok(a[3]);
}

// bsdthread_terminate(stackaddr, size, kthport, sem)
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a) {
  worker_exit(c.th->thread_port);
  if (a[0] && a[1]) vm::deallocate(a[0], a[1]);
  if (a[3]) ipc::semaphore_signal(static_cast<uint32_t>(a[3]), false);
  // The thread is gone: so is its port, and the right libpthread kept for it (a[2]) is
  // released, as XNU does here.
  if (a[2]) {
    ipc::kobject_destroy(static_cast<uint32_t>(a[2]));
    ipc::port_deallocate(static_cast<uint32_t>(a[2]));
    if (c.th->thread_port == a[2]) c.th->thread_port = 0;
  }
  if (gettid() == getpid()) {
    // The main thread (dispatch_main): a host leader that exits turns the process into
    // a zombie in /proc while its threads run on. Park it instead.
    while (!exec_stop_requested()) pause();
    exit_for_exec();
  }
  thread_retire();
  pthread_exit(nullptr);
}

// workq_kernreturn(options, item, affinity, prio)
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a) {
  uint32_t op = static_cast<uint32_t>(a[0]);
  switch (op) {
    case 0x020:  // WQOPS_QUEUE_REQTHREADS(n = a[2], priority = a[3])
    case 0x030: {
      int n = static_cast<int>(a[2]);
      Request rq{upcall_from_priority(a[3])};
      Hold h(g_wq_lock);
      for (int i = 0; i < n; ++i) start_worker(rq);
      return trap::Sys::ok();
    }
    case 0x004:  // WQOPS_THREAD_RETURN: park; never returns to the caller
      park_worker(c, 0, 0, false);
      return trap::Sys::ok(c.x()[0], c.x()[1]);  // keeps the new x0/x1
    case 0x100:  // WQOPS_THREAD_WORKLOOP_RETURN(eventlist, nevents)
      park_worker(c, a[1], static_cast<int>(a[2]), false, true);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x040:  // WQOPS_THREAD_KEVENT_RETURN(eventlist, nevents)
      park_worker(c, a[1], static_cast<int>(a[2]), true);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x010:  // QUEUE_NEWSPISUPP
    case 0x080:  // SET_EVENT_MANAGER_PRIORITY
    case 0x400:  // SETUP_DISPATCH
      return trap::Sys::ok();
    case 0x200:  // SHOULD_NARROW
      return trap::Sys::ok(0);
    default:
      ILOG(kMissing, "workq_kernreturn op %#x", op);
      return trap::Sys::fail(darwin::ENOTSUP_);
  }
}

}  // namespace idroid::threads
