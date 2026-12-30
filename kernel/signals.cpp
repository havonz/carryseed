// SPDX-License-Identifier: GPL-3.0-or-later

#include "debuginfo.h"
#include "signals.h"
#include <climits>
#include <cstdarg>
#include <dirent.h>
#include <pthread.h>

#include <asm/sigcontext.h>
#include <cstdint>
#include <cstdio>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <fcntl.h>
#include <time.h>
#include <cstdlib>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <linux/futex.h>

#include "commpage.h"
#include "crashreport.h"
#include "darwin.h"
#include "ipc.h"
#include "isa_compat.h"
#include "kevent.h"
#include "loader.h"
#include "path.h"
#include "log.h"
#include "threads.h"
#include "mapeof.h"
#include "memobj.h"
#include "proc.h"
#include "sigwait.h"
#include "trap.h"
#include "vm.h"

extern "C" void idroid_signal_entry(int, siginfo_t*, void*);
extern "C" __attribute__((visibility("hidden"))) uint32_t g_pending_guest_sigs = 0;
extern "C" __attribute__((visibility("hidden"))) uint8_t g_need_reap_children = 0;
// Read by the clock fast path in entry.S as one byte, like g_need_reap_children.
extern "C" __attribute__((visibility("hidden"))) std::atomic<bool> g_sigchld_autoreap{false};
static_assert(sizeof(std::atomic<bool>) == 1 && std::atomic<bool>::is_always_lock_free);

namespace idroid {
namespace d = darwin;

namespace {
// Host-TLS mirror of this thread's ThreadHost so idroid_enter_guest_regs can load
// ThreadHost* into TPIDR_EL0 even when called from a regular host pthread stack.
thread_local ThreadHost* g_tls_th = nullptr;
constexpr int kExecSignal = 62;  // private real-time signal, independent of Darwin's masks
}  // namespace

// Darwin POSIX signals that ikernel safely maps to Linux signals for guest delivery/masking.
// Fault signals (SIGILL/SIGTRAP/SIGFPE/SIGBUS/SIGSEGV/SIGSYS), uncatchable signals
// (SIGKILL/SIGSTOP), and ikernel internal signals (kDumpSignal/kSuspendSignal) are excluded.
static constexpr int kDeliverableDarwinSigs[] = {
    1 /*SIGHUP*/,  2 /*SIGINT*/,   3 /*SIGQUIT*/,  6 /*SIGABRT*/,  13 /*SIGPIPE*/,
    14 /*SIGALRM*/, 15 /*SIGTERM*/, 16 /*SIGURG*/,  18 /*SIGTSTP*/, 19 /*SIGCONT*/,
    20 /*SIGCHLD*/, 21 /*SIGTTIN*/, 22 /*SIGTTOU*/, 23 /*SIGIO*/,   24 /*SIGXCPU*/,
    25 /*SIGXFSZ*/, 26 /*SIGVTALRM*/, 27 /*SIGPROF*/, 28 /*SIGWINCH*/, 30 /*SIGUSR1*/,
    31 /*SIGUSR2*/,
};

static bool is_deliverable_darwin_sig(int dsig) {
  for (int s : kDeliverableDarwinSigs)
    if (s == dsig) return true;
  return false;
}

static int deliverable_linux_to_darwin(int lsig) {
  if (lsig == SIGSYS || lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL ||
      lsig == SIGTRAP || lsig == SIGFPE || lsig == kDumpSignal || lsig == kSuspendSignal)
    return 0;
  int dsig = proc::linux_signal_to_darwin(lsig);
  return is_deliverable_darwin_sig(dsig) ? dsig : 0;
}

static constexpr uint32_t kUncatchableDarwinMask = (1u << (9 - 1)) | (1u << (17 - 1));

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg, bool own) {
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  sigaddset(&set, kExecSignal);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&set, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &set, &old);
  int r = pthread_create(t, attr, main, arg);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  // ikernel's own threads go by its name, which another process's thread list leaves out; a
  // guest thread takes its own (none) in thread_prepare.
  if (r == 0 && own) pthread_setname_np(*t, kHostThreadName);
  return r;
}

// kDumpSignal reaches guest threads only: the signal entry finds a thread's block from its
// alternate stack, which the kernel's own threads (timers, the panel's link) do not have.
// The process starts with it blocked, and a thread takes it while it can run guest code.
static void dump_signal_mask(int how) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  sigaddset(&set, kExecSignal);
  pthread_sigmask(how, &set, nullptr);
}
extern char g_exe_path[1024];

namespace {

// The blocks (a thread's ThreadHost and the stack its traps run on) of threads that have
// ended. A thread cannot unmap the stack it is ending on, so its block waits here until
// the thread is gone and the next new thread takes it over.
struct Retired {
  uint64_t base;
  int32_t tid;
};
constexpr int kMaxRetired = 256;
Retired g_retired[kMaxRetired];
int g_nretired = 0;
std::atomic<int> g_retired_lock{0};

struct RetiredHold {
  RetiredHold() { while (g_retired_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~RetiredHold() { g_retired_lock.store(0, std::memory_order_release); }
};

bool thread_gone(int32_t tid) { return syscall(SYS_tgkill, getpid(), tid, 0) != 0 && errno == ESRCH; }

// A retired block whose thread is gone (0: none).
uint64_t take_retired() {
  RetiredHold h;
  for (int i = 0; i < g_nretired; ++i)
    if (thread_gone(g_retired[i].tid)) {
      uint64_t base = g_retired[i].base;
      g_retired[i] = g_retired[--g_nretired];
      return base;
    }
  return 0;
}

// The threads that can run guest code, for thread_suspend_port to find by their ports.
constexpr int kMaxLive = 1024;
std::atomic<ThreadHost*> g_live[kMaxLive];
std::atomic<int> g_unregistered{0};

void live_add(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* none = nullptr;
    if (slot.compare_exchange_strong(none, th)) return;
  }
  g_unregistered.fetch_add(1);
  logf("ikernel: more than %d threads: thread_suspend will not find thread %d", kMaxLive, th->host_tid);
}

void live_remove(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* was = th;
    if (slot.compare_exchange_strong(was, nullptr)) return;
  }
  g_unregistered.fetch_sub(1);
}

}  // namespace
uint64_t live_threads_table() {
  static_assert(sizeof g_live == DebugInfo::kMaxThreads * sizeof(uint64_t));
  return reinterpret_cast<uint64_t>(g_live);
}
namespace {

bool live_has(const ThreadHost* th) {
  for (auto& slot : g_live)
    if (slot.load(std::memory_order_acquire) == th) return true;
  return false;
}

ThreadHost* live_find(uint32_t port) {
  if (!port) return nullptr;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (th && __atomic_load_n(&th->thread_port, __ATOMIC_ACQUIRE) == port) return th;
  }
  // task_threads can hand out another name for a thread whose own name was dropped: it
  // names the same port, whose stable key the thread keeps.
  uint64_t key = ipc::kobject_key(port, mig::Kobj::kThread);
  if (!key) return nullptr;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (th && __atomic_load_n(&th->thread_port_key, __ATOMIC_ACQUIRE) == key) return th;
  }
  return nullptr;
}

}  // namespace

extern char g_exe_path[1024];

bool debugged(int32_t host_pid) {
  char path[40], text[2048];
  if (host_pid) snprintf(path, sizeof path, "/proc/%d/status", host_pid);
  int fd = open(host_pid ? path : "/proc/self/status", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = read(fd, text, sizeof text - 1);
  close(fd);
  if (n <= 0) return false;
  text[n] = 0;
  const char* at = strstr(text, "TracerPid:");
  return at && atoi(at + 10) > 0;
}

bool debugger_told(ucontext_t* uc, int dsig, int type, int64_t code, int64_t subcode) {
  ThreadHost* th = g_tls_th;
  if (!th || !debugged()) return false;
  ucontext_t* was = th->in_call;
  th->in_call = uc;
  register uint64_t x0 asm("x0") = static_cast<uint64_t>(dsig);
  register uint64_t x1 asm("x1") = static_cast<uint64_t>(type);
  register uint64_t x2 asm("x2") = static_cast<uint64_t>(code);
  register uint64_t x3 asm("x3") = static_cast<uint64_t>(subcode);
  asm volatile("brk #0x7d8" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "memory");
  th->in_call = was;
  return true;
}

namespace {

long futex(int32_t* word, int op, int32_t val, const struct timespec* ts = nullptr) {
  return syscall(SYS_futex, word, op, val, ts, nullptr, 0);
}

int32_t load(const int32_t* w) { return __atomic_load_n(w, __ATOMIC_SEQ_CST); }

// Stands still with the guest registers `uc` while the thread is suspended.
void park(ThreadHost* th, ucontext_t* uc) {
  int saved = errno;
  for (;;) {
    th->stopped_uc = uc;
    __atomic_store_n(&th->stopped, 1, __ATOMIC_SEQ_CST);
    futex(&th->stopped, FUTEX_WAKE_PRIVATE, INT32_MAX);
    for (int32_t c; (c = load(&th->suspend_count)) > 0;) {
      if (exec_stop_requested()) threads::exit_for_exec();
      futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
    }
    __atomic_store_n(&th->stopped, 0, __ATOMIC_SEQ_CST);
    // A suspend between the count reaching 0 and `stopped` clearing saw the thread stopped:
    // it stays so.
    if (load(&th->suspend_count) == 0) break;
  }
  errno = saved;
}

// Darwin arm64 signal ABI structures (public XNU/Darwin layouts for 64-bit arm64).
struct DarwinSigInfo {
  int32_t signo;
  int32_t err;
  int32_t code;
  int32_t pid;
  uint32_t uid;
  int32_t status;
  uint64_t addr;
  uint64_t value;
  int64_t band;
  uint64_t pad[7];
};
static_assert(sizeof(DarwinSigInfo) == 104);

struct DarwinSigAltStack {
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags;
  int32_t _pad;
};
static_assert(sizeof(DarwinSigAltStack) == 24);

struct DarwinUContext64 {
  int32_t uc_onstack;
  uint32_t uc_sigmask;
  DarwinSigAltStack uc_stack;
  uint64_t uc_link;
  uint64_t uc_mcsize;
  uint64_t uc_mcontext;
};
static_assert(sizeof(DarwinUContext64) == 56);

struct DarwinExceptionState64 {
  uint64_t far;
  uint32_t esr;
  uint32_t exception;
};

struct DarwinThreadState64 {
  uint64_t x[29];
  uint64_t fp;
  uint64_t lr;
  uint64_t sp;
  uint64_t pc;
  uint32_t cpsr;
  uint32_t pad;
};
static_assert(sizeof(DarwinThreadState64) == 272);

struct DarwinNeonState64 {
  uint64_t v[64];
  uint32_t fpsr;
  uint32_t fpcr;
  uint64_t pad;
};
static_assert(sizeof(DarwinNeonState64) == 528);

struct DarwinMContext64 {
  DarwinExceptionState64 es;
  DarwinThreadState64 ss;
  DarwinNeonState64 ns;
};
static_assert(sizeof(DarwinMContext64) == 816);

struct alignas(16) DarwinSigFrame {
  DarwinSigInfo si;
  uint8_t _pad0[8];
  DarwinUContext64 uc;
  uint8_t _pad1[8];
  DarwinMContext64 mc;
};
static_assert(__builtin_offsetof(DarwinSigFrame, uc) == 112);
static_assert(__builtin_offsetof(DarwinSigFrame, mc) == 176);
static_assert((sizeof(DarwinSigFrame) & 15) == 0);

constexpr int kDarwinSaOnstack = 0x0001;
constexpr int kDarwinSaRestart = 0x0002;
constexpr int kDarwinSaResethand = 0x0004;
constexpr int kDarwinSaNocldstop = 0x0008;
constexpr int kDarwinSaNodefer = 0x0010;
constexpr int kDarwinSaNocldwait = 0x0020;
constexpr int kDarwinSaSiginfo = 0x0040;
constexpr int kDarwinSsOnstack = 0x0001;
constexpr int kDarwinSsDisable = 0x0004;
constexpr int kUcTrad = 1;
constexpr int kUcFlavor = 30;
constexpr uint32_t kUcSetAltStack = 0x40000000u;
constexpr uint32_t kUcResetAltStack = 0x80000000u;

struct GuestSigAction {
  uint64_t handler;  // 0 = SIG_DFL, 1 = SIG_IGN, else user handler
  uint64_t tramp;    // _sigtramp address from libsystem_platform
  uint32_t mask;     // Darwin 32-bit sa_mask
  int32_t flags;     // Darwin SA_* flags
};

GuestSigAction g_guest_actions[32];
std::atomic<int> g_sigact_lock{0};
std::atomic<bool> g_sigchld_caught{false};
siginfo_t g_pending_siginfo[32];
int32_t g_pending_sender_pid[32];

int32_t translate_sender_pid(const siginfo_t* lsi) {
  if (!lsi) return 0;
  int32_t gpid = (lsi->si_pid > 0) ? proc::guest_pid_of_signal_safe(lsi->si_pid) : -1;
  return gpid > 0 ? gpid : lsi->si_pid;
}

// EVFILT_SIGNAL: signals posted to this process, by Darwin number, and a word bumped at each.
std::atomic<uint32_t> g_sig_posts[32];
std::atomic<uint32_t> g_sig_posts_word{0};
std::atomic<uint32_t> g_sig_watched{0};  // bit dsig-1: a signal knote watches it

void note_signal_posted(int dsig) {  // async-signal-safe
  g_sig_posts[dsig].fetch_add(1, std::memory_order_relaxed);
  g_sig_posts_word.fetch_add(1, std::memory_order_release);
  syscall(SYS_futex, &g_sig_posts_word, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

// A watched signal the guest ignores: ikernel's handler takes it (it counts it and goes no
// further) instead of Linux discarding it.
void install_counting_handler(int lsig) {
  struct sigaction sa{};
  sigemptyset(&sa.sa_mask);
  sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
  sigaction(lsig, &sa, nullptr);
}

struct SigActHold {
  SigActHold() { while (g_sigact_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~SigActHold() { g_sigact_lock.store(0, std::memory_order_release); }
};

fpsimd_context* find_fpsimd(mcontext_t& m) {
  auto* p = m.__reserved;
  auto* end = p + sizeof m.__reserved;
  while (static_cast<size_t>(end - p) >= sizeof(_aarch64_ctx)) {
    auto* hdr = reinterpret_cast<_aarch64_ctx*>(p);
    if (hdr->size < sizeof *hdr || (hdr->size & 15) || hdr->size > end - p) break;
    if (hdr->magic == FPSIMD_MAGIC && hdr->size == sizeof(fpsimd_context))
      return reinterpret_cast<fpsimd_context*>(p);
    p += hdr->size;
  }
  return nullptr;
}

// pthread_exit disables delivery before it runs destructors. The mask the
// guest sees is unchanged, but neither a syscall return nor a temporary
// wait mask may let the host choose this thread for a process signal.
uint32_t delivery_mask(const ThreadHost* th, uint32_t requested) {
  return th && th->no_signals ? ~0u : requested;
}

void sync_host_sigmask(uint32_t dmask) {
  dmask = delivery_mask(g_tls_th, dmask);
  sigset_t add{}, del{};
  sigemptyset(&add);
  sigemptyset(&del);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(&add, lsig);
    else sigaddset(&del, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &add, nullptr);
  pthread_sigmask(SIG_UNBLOCK, &del, nullptr);
}

uint32_t read_host_sigmask_darwin() {
  sigset_t cur{};
  sigemptyset(&cur);
  pthread_sigmask(SIG_SETMASK, nullptr, &cur);
  uint32_t dmask = 0;
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0 && sigismember(&cur, lsig) == 1) dmask |= 1u << (dsig - 1);
  }
  return dmask;
}

void apply_darwin_mask_to_sigset(uint32_t dmask, sigset_t* set) {
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(set, lsig);
    else sigdelset(set, lsig);
  }
}

bool deliver_guest_signal_frame(ThreadHost* th, ucontext_t* uc, int dsig, const GuestSigAction& act,
                                const siginfo_t* lsi, int32_t sender_pid, uint32_t saved_dmask,
                                bool from_host_signal) {
  if (act.handler <= 1 || !act.tramp || !vm::in_guest(act.tramp)) return false;
  auto& m = uc->uc_mcontext;
  uint64_t frame_sp = 0;
  bool use_alt = false;
  if ((act.flags & kDarwinSaOnstack) && th && !(th->altstack_flags & kDarwinSsDisable) &&
      !th->on_altstack && th->altstack_sp && th->altstack_size >= sizeof(DarwinSigFrame) + 128) {
    frame_sp = (th->altstack_sp + th->altstack_size - sizeof(DarwinSigFrame)) & ~15ull;
    use_alt = true;
  } else {
    if (m.sp < sizeof(DarwinSigFrame) + 128) return false;
    frame_sp = (m.sp - 128 - sizeof(DarwinSigFrame)) & ~15ull;
  }
  if (!vm::range_in_guest(frame_sp, sizeof(DarwinSigFrame))) return false;

  DarwinSigFrame frame{};
  frame.si.signo = dsig;
  if (lsi) {
    frame.si.err = lsi->si_errno ? d::err(lsi->si_errno) : 0;
    frame.si.code = lsi->si_code;
    frame.si.pid = sender_pid;
    frame.si.uid = lsi->si_uid;
    frame.si.status = lsi->si_status;
  }
  frame.uc.uc_onstack = (th && th->on_altstack) ? 1 : 0;
  frame.uc.uc_sigmask = saved_dmask;
  if (th) {
    frame.uc.uc_stack.ss_sp = th->altstack_sp;
    frame.uc.uc_stack.ss_size = th->altstack_size;
    frame.uc.uc_stack.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
  } else {
    frame.uc.uc_stack.ss_flags = kDarwinSsDisable;
  }
  frame.uc.uc_mcsize = sizeof(DarwinMContext64);
  frame.uc.uc_mcontext = frame_sp + offsetof(DarwinSigFrame, mc);

  for (int i = 0; i < 29; ++i) frame.mc.ss.x[i] = m.regs[i];
  frame.mc.ss.fp = m.regs[29];
  frame.mc.ss.lr = m.regs[30];
  frame.mc.ss.sp = m.sp;
  frame.mc.ss.pc = m.pc;
  frame.mc.ss.cpsr = static_cast<uint32_t>(m.pstate & 0xffffffffull);

  if (th && uc == &th->fast_uc) {
    memcpy(frame.mc.ns.v, th->fast_q, sizeof frame.mc.ns.v);
    uint64_t fpsr = 0, fpcr = 0;
    asm volatile("mrs %0, fpsr" : "=r"(fpsr));
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    frame.mc.ns.fpsr = static_cast<uint32_t>(fpsr);
    frame.mc.ns.fpcr = static_cast<uint32_t>(fpcr);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(frame.mc.ns.v, fp->vregs, sizeof frame.mc.ns.v);
    frame.mc.ns.fpsr = fp->fpsr;
    frame.mc.ns.fpcr = fp->fpcr;
  }

  // Through copy_out, which fails where the stack cannot be written (a thread that overflowed
  // its stack faults on it, and a frame below it would fault here in ikernel).
  if (!trap::copy_out(frame_sp, &frame, sizeof frame)) return false;

  uint32_t new_dmask = saved_dmask | act.mask;
  if (!(act.flags & kDarwinSaNodefer)) new_dmask |= 1u << (dsig - 1);
  new_dmask &= ~kUncatchableDarwinMask;
  if (th) {
    th->guest_sigmask = new_dmask;
    if (use_alt) th->on_altstack = 1;
  }
  if (from_host_signal) {
    apply_darwin_mask_to_sigset(delivery_mask(th, new_dmask), &uc->uc_sigmask);
  } else {
    sync_host_sigmask(new_dmask);
  }

  const uint64_t orig_pc = m.pc;
  m.regs[0] = act.handler;
  m.regs[1] = (act.flags & kDarwinSaSiginfo) ? kUcFlavor : kUcTrad;
  m.regs[2] = static_cast<uint64_t>(dsig);
  m.regs[3] = frame_sp + offsetof(DarwinSigFrame, si);
  m.regs[4] = frame_sp + offsetof(DarwinSigFrame, uc);
  m.regs[5] = 0;
  // Darwin keeps the thread pointer outside the saved general registers.
  // Guest TLS loads use x18 here, even in a handler interrupting code that
  // temporarily clobbered it. Use the thread's registered base on entry.
  if (th && th->tsd) m.regs[18] = th->tsd;
  m.regs[30] = orig_pc;
  m.sp = frame_sp;
  m.pc = act.tramp;
  m.pstate &= ~0xf0000000ull;
  return true;
}

__attribute__((noinline)) void deliver_pending_guest_signal(ThreadHost* th, ucontext_t* uc) {
  if (__atomic_exchange_n(&g_need_reap_children, 0, __ATOMIC_ACQ_REL) ||
      (g_sigchld_autoreap.load(std::memory_order_acquire) &&
       !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
    proc::reap_auto_reaped_children();
  }
  if (!th) return;
  const bool from_sigsuspend = th->has_sigsuspend_restore != 0;
  const uint32_t check_mask = delivery_mask(th, from_sigsuspend ? th->sigsuspend_temp_mask : th->guest_sigmask);
  const uint32_t restore_mask = from_sigsuspend ? th->sigsuspend_restore_mask : th->guest_sigmask;
  const bool can_restart = th->can_restart != 0;
  th->can_restart = 0;

  uint32_t th_pend = __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE);
  uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
  uint32_t avail = (th_pend | gl_pend) & ~check_mask;
  if (!avail) {
    if (from_sigsuspend) th->has_sigsuspend_restore = 0;
    return;
  }

  for (int dsig = 1; dsig <= 31; ++dsig) {
    uint32_t bit = 1u << (dsig - 1);
    if (!(avail & bit)) continue;
    bool claimed = false;
    if (th_pend & bit) {
      if (__atomic_fetch_and(&th->pending_sigs, ~bit, __ATOMIC_ACQ_REL) & bit) claimed = true;
    }
    if (!claimed && (gl_pend & bit)) {
      if (__atomic_fetch_and(&g_pending_guest_sigs, ~bit, __ATOMIC_ACQ_REL) & bit) claimed = true;
    }
    if (!claimed) continue;

    GuestSigAction act{};
    {
      SigActHold h;
      act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        int lsig = proc::darwin_signal_to_linux(dsig);
        if (lsig > 0) signal(lsig, SIG_DFL);
      }
    }
    siginfo_t si_copy = g_pending_siginfo[dsig];
    int32_t sender_pid = g_pending_sender_pid[dsig];
    if (act.handler > 1 && act.tramp) {
      th->has_sigsuspend_restore = 0;
      if (can_restart && (act.flags & kDarwinSaRestart)) {
        uc->uc_mcontext.pc = th->restart_pc;
        uc->uc_mcontext.regs[0] = th->restart_x0;
        uc->uc_mcontext.regs[16] = th->restart_x16;
        uc->uc_mcontext.pstate = th->restart_pstate;
      }
      if (deliver_guest_signal_frame(th, uc, dsig, act, &si_copy, sender_pid, restore_mask, false)) return;
    }
  }
  if (from_sigsuspend) th->has_sigsuspend_restore = 0;
}

// The system call a thread is in: entered, and left (where it stops if suspended meanwhile).
// call_state is 1 in a call, 2 once a suspender has taken the call's registers as the
// thread's (the thread is then stopped without a signal, which would interrupt the call).
inline void call_enter(ThreadHost* th, ucontext_t* uc) {
  th->in_call = uc;
  __atomic_store_n(&th->call_state, 1, __ATOMIC_SEQ_CST);
}

inline void call_leave(ThreadHost* th, ucontext_t* uc) {
  if (__builtin_expect(load(&th->exec_stop), 0)) threads::exit_for_exec();
  int32_t was = __atomic_exchange_n(&th->call_state, 0, __ATOMIC_SEQ_CST);
  if (__builtin_expect(was == 2 || load(&th->suspend_count) > 0, 0)) park(th, uc);
  th->in_call = nullptr;
  // Fast path after the SEQ_CST exchange above: skip atomic RMWs and signal delivery when
  // no pending signal, autoreap state, or syscall restart/sigsuspend restore is active.
  const uint32_t work =
      __atomic_load_n(&th->pending_sigs, __ATOMIC_RELAXED) |
      __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_RELAXED) |
      static_cast<uint32_t>(__atomic_load_n(&g_need_reap_children, __ATOMIC_RELAXED)) |
      static_cast<uint32_t>(g_sigchld_autoreap.load(std::memory_order_relaxed)) |
      th->can_restart | th->has_sigsuspend_restore;
  if (__builtin_expect(work != 0, 0)) deliver_pending_guest_signal(th, uc);
}

}  // namespace

void stop_if_suspended(ThreadHost* th, ucontext_t* uc) {
  if (load(&th->suspend_count) > 0) park(th, uc);
}

int thread_suspend_port(uint32_t port) {
  ThreadHost* th = live_find(port);
  if (!th) {
    logf("ikernel: thread_suspend: no thread of port %#x", port);
    return 4;  // KERN_INVALID_ARGUMENT
  }
  if (th == g_tls_th) return 4;  // suspending oneself: nothing would resume it here
  if (__atomic_fetch_add(&th->suspend_count, 1, __ATOMIC_SEQ_CST) > 0) return 0;
  for (int tries = 0; tries < 500; ++tries) {
    if (load(&th->stopped)) return 0;
    int32_t in = 1;
    if (__atomic_compare_exchange_n(&th->call_state, &in, 2, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ||
        in == 2)
      return 0;
    if (syscall(SYS_tgkill, getpid(), th->host_tid, kSuspendSignal) != 0 && errno == ESRCH) return 0;
    struct timespec ts = {0, 2 * 1000 * 1000};
    futex(&th->stopped, FUTEX_WAIT_PRIVATE, 0, &ts);
  }
  logf("ikernel: thread_suspend: thread %d did not stop in a second", th->host_tid);
  __atomic_fetch_sub(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
  return 5;  // KERN_FAILURE
}

int thread_resume_port(uint32_t port) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  for (int32_t c = load(&th->suspend_count);;) {
    if (c <= 0) return 5;  // KERN_FAILURE: not suspended
    if (__atomic_compare_exchange_n(&th->suspend_count, &c, c - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      if (c == 1) futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
      return 0;
    }
  }
}

namespace {

constexpr uint32_t kStateWords = 68;  // ARM_THREAD_STATE64_COUNT

// A thread's registers as thread state: ARM_THREAD_STATE64 (6), or the unified
// ARM_THREAD_STATE (1), which says which it is in two words first. False for other flavors.
bool state_from_uc(const ucontext_t* uc, uint32_t flavor, uint32_t* out, uint32_t* count) {
  uint32_t head = flavor == 1 ? 2 : 0;
  if ((flavor != 6 && flavor != 1) || *count < head + kStateWords) return false;
  const auto& m = uc->uc_mcontext;
  // arm_thread_state64: x0..x28, fp, lr, sp, pc, cpsr, flags (NO_PTRAUTH: plain pointers)
  uint64_t st[34];
  for (int i = 0; i < 29; ++i) st[i] = m.regs[i];
  st[29] = m.regs[29];
  st[30] = m.regs[30];
  st[31] = m.sp;
  st[32] = m.pc;
  uint32_t tail[2] = {static_cast<uint32_t>(m.pstate), 1};
  memcpy(&st[33], tail, 8);
  if (head) {
    out[0] = 6;  // ARM_THREAD_STATE64
    out[1] = kStateWords;
  }
  memcpy(out + head, st, sizeof st);
  *count = head + kStateWords;
  return true;
}

// The other way. Of cpsr only the condition flags are the thread's to set. Where the state
// says its pointers are signed (no NO_PTRAUTH flag) the signature bits are taken off rather
// than checked, which XNU does: a state signed by another thread's keys is taken here.
bool state_to_uc(ucontext_t* uc, uint32_t flavor, const uint32_t* in, uint32_t count) {
  if (flavor == 1) {
    if (count < 2 + kStateWords || in[0] != 6) return false;
    in += 2;
  } else if (flavor != 6 || count < kStateWords) {
    return false;
  }
  uint64_t st[34];
  memcpy(st, in, sizeof st);
  uint32_t tail[2];
  memcpy(tail, &st[33], 8);
  if (!(tail[1] & 1))
    for (int i = 29; i <= 32; ++i) st[i] &= 0x0000ffffffffffffull;
  auto& m = uc->uc_mcontext;
  for (int i = 0; i <= 30; ++i) m.regs[i] = st[i];
  m.sp = st[31];
  m.pc = st[32];
  m.pstate = (m.pstate & ~0xf0000000ull) | (tail[0] & 0xf0000000u);
  return true;
}

// The registers of a thread that stands still: one's own in a call, a suspended thread's,
// or those of a thread waiting for the answer to its exception message.
ucontext_t* still_uc(ThreadHost* th, const char* what) {
  if (th == g_tls_th) return th->in_call;
  if (load(&th->exc_wait)) return __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
  if (load(&th->suspend_count) <= 0) {
    logf("ikernel: %s of thread %d, which is not suspended", what, th->host_tid);
    return nullptr;
  }
  return load(&th->stopped) ? th->stopped_uc : __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
}

}  // namespace

int thread_get_state_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  if ((flavor != 6 && flavor != 1) || *count < (flavor == 1 ? 2 : 0) + kStateWords) {
    logf("ikernel: thread_get_state: flavor %u count %u", flavor, *count);
    return 4;
  }
  ucontext_t* uc = still_uc(th, "thread_get_state");
  if (!uc) return 5;
  return state_from_uc(uc, flavor, out, count) ? 0 : 4;
}

namespace {

// A host thread's CPU time, user and system, in microseconds: the thread's CPU clock, split as
// the tick counts of /proc's stat split it. `state` gets
// stat's state letter.
void host_thread_times(int tid, uint64_t* user_us, uint64_t* sys_us, char* state, int host_pid = 0) {
  *user_us = *sys_us = 0;
  *state = 'S';
  char path[64], buf[512];
  if (host_pid > 0)
    snprintf(path, sizeof path, "/proc/%d/task/%d/stat", host_pid, tid);
  else
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return;
  buf[n] = 0;
  // After the name in parentheses (which can hold spaces): state, then fields 4.. ; utime and
  // stime are fields 14 and 15.
  const char* p = strrchr(buf, ')');
  if (!p || !p[1]) return;
  p += 2;
  *state = *p;
  unsigned long long ut = 0, st = 0;
  int field = 3;
  for (const char* q = p; *q && field < 15; ++q) {
    if (*q != ' ') continue;
    ++field;
    if (field == 14) ut = strtoull(q + 1, nullptr, 10);
    if (field == 15) st = strtoull(q + 1, nullptr, 10);
  }
  long hz = sysconf(_SC_CLK_TCK);
  if (hz <= 0) hz = 100;
  uint64_t total_us = (ut + st) * 1000000ull / static_cast<uint64_t>(hz);
  // The thread's CPU clock (Linux's CPUCLOCK_SCHED for a thread id: ((~tid) << 3) | 6) counts
  // to the nanosecond, where the ticks count by tens of milliseconds.
  struct timespec ts;
  const clockid_t clock = static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | 6);
  if (clock_gettime(clock, &ts) == 0) {
    uint64_t us = static_cast<uint64_t>(ts.tv_sec) * 1000000 + static_cast<uint64_t>(ts.tv_nsec) / 1000;
    if (us > total_us) total_us = us;
  }
  if (ut + st == 0) {
    *user_us = total_us;
  } else {
    *sys_us = total_us * st / (ut + st);
    *user_us = total_us - *sys_us;
  }
}

}  // namespace

// A failed Darwin socket send posts to the process. In particular, when
// the sending thread blocks SIGPIPE, another guest thread may take it.
// Keep the selected block alive through tgkill, and never target a helper.
void guest_post_sigpipe() {
  RetiredHold hold;
  const pid_t pid = getpid();
  int eligible = 0, pending = 0;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || __atomic_load_n(&th->no_signals, __ATOMIC_ACQUIRE) || load(&th->exec_stop)) continue;
    const int tid = th->host_tid;
    // A fork from a worker can leave the main thread in a later slot.
    // Prefer that thread when eligible, and keep the signal pending there
    // when all threads block it, even if the sending worker exits.
    const uint32_t mask = __atomic_load_n(&th->guest_sigmask, __ATOMIC_ACQUIRE);
    if (mask & (1u << (SIGPIPE - 1))) {
      if (!pending || tid == pid) pending = tid;
    } else {
      if (!eligible || tid == pid) eligible = tid;
      if (tid == pid) break;
    }
  }
  const int target = eligible ? eligible : pending;
  if (target) syscall(SYS_tgkill, pid, target, SIGPIPE);
}

int guest_signal_self(ThreadHost* th, int dsig, ucontext_t* uc) {
  if (dsig < 0 || dsig > 31) return d::EINVAL_;
  if (th->no_signals || exec_stop_requested()) return d::ESRCH_;
  if (!dsig) return 0;
  crashreport::signal_to_self(dsig, th->guest_sigmask, uc);
  // Host faults and ikernel's own signals cannot be forwarded to Linux.
  if (!is_deliverable_darwin_sig(dsig)) return d::ENOTSUP_;
  const int lsig = proc::darwin_signal_to_linux(dsig);
  {
    SigActHold h;
    const uint64_t handler = g_guest_actions[dsig].handler;
    struct sigaction cur{};
    const bool inherited_ignore = !handler && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN;
    // Linux can retain an ignored signal on a blocked thread.
    if (sigwait::ignores(dsig, handler, inherited_ignore)) return 0;
  }
  // Keep blocked posts on the sender for sigpending and sigwait. SI_QUEUE
  // distinguishes them from process SIGPIPE, which also uses a specific
  // host thread but must still notify EVFILT_SIGNAL.
  siginfo_t post{};
  post.si_signo = lsig;
  post.si_code = SI_QUEUE;
  post.si_pid = getpid();
  post.si_uid = getuid();
  return syscall(SYS_rt_tgsigqueueinfo, post.si_pid, gettid(), lsig, &post) == 0 ? 0 : d::err(errno);
}

void guest_disable_threadsignal(ThreadHost* th) {
  if (!th) return;
  __atomic_store_n(&th->no_signals, 1, __ATOMIC_RELEASE);
  sync_host_sigmask(th->guest_sigmask);
}

void thread_set_name(const char* name, size_t len) {
  ThreadHost* th = g_tls_th;
  if (!th) return;
  if (len > sizeof th->name - 1) len = sizeof th->name - 1;
  memset(th->name, 0, sizeof th->name);
  memcpy(th->name, name, len);
  // The host thread's name too (15 characters), where another process reads it (thread_list).
  char host[16] = {};
  memcpy(host, name, len < 15 ? len : 15);
  prctl(PR_SET_NAME, host, 0, 0, 0);
}

namespace {

// struct proc_threadinfo (112 bytes): user and system time in nanoseconds, cpu_usage, policy,
// run_state, flags, sleep_time, curpri, priority, maxpriority, then the name (64).
void proc_threadinfo(uint8_t* b, uint64_t user_us, uint64_t sys_us, bool running, const char* name) {
  memset(b, 0, 112);
  uint64_t t[2] = {user_us * 1000, sys_us * 1000};
  memcpy(b, t, sizeof t);
  // As thread_info's: running or waiting (TH_FLAGS_SWAPPED), a default thread's priorities.
  int32_t v[8] = {0, 1 /*POLICY_TIMESHARE*/, running ? 1 : 3, running ? 0 : 1, 0, 31, 31, 63};
  memcpy(b + 16, v, sizeof v);
  snprintf(reinterpret_cast<char*>(b + 48), 64, "%s", name);
}

}  // namespace

uint32_t thread_list(int host_pid, uint64_t* out, uint32_t max, bool ids) {
  uint32_t n = 0;
  if (host_pid <= 0) {
    RetiredHold h;
    for (auto& slot : g_live) {
      ThreadHost* th = slot.load(std::memory_order_acquire);
      if (!th || !th->host_tid) continue;
      if (n < max) out[n] = ids ? static_cast<uint64_t>(th->host_tid) : th->tsd;
      ++n;
    }
    return n;
  }
  // Another process's guest threads are its host threads but for ikernel's own, which are
  // named so (create_host_thread); their handle is their id, as nothing else of them is known.
  char dir[64], path[96], comm[32];
  snprintf(dir, sizeof dir, "/proc/%d/task", host_pid);
  DIR* dp = opendir(dir);
  if (!dp) return 0;
  while (dirent* e = readdir(dp)) {
    char* end = nullptr;
    long tid = strtol(e->d_name, &end, 10);
    if (end == e->d_name || *end || tid <= 0) continue;
    snprintf(path, sizeof path, "%s/%ld/comm", dir, tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t l = read(fd, comm, sizeof comm - 1);
    close(fd);
    if (l > 0 && comm[l - 1] == '\n') --l;
    comm[l > 0 ? l : 0] = 0;
    if (!strcmp(comm, kHostThreadName)) continue;
    if (n < max) out[n] = static_cast<uint64_t>(tid);
    ++n;
  }
  closedir(dp);
  return n;
}

bool thread_list_info(int host_pid, const char* program, uint64_t key, bool by_id, uint8_t* out) {
  uint64_t user_us, sys_us;
  char st;
  if (host_pid <= 0) {
    RetiredHold h;
    for (auto& slot : g_live) {
      ThreadHost* th = slot.load(std::memory_order_acquire);
      if (!th || !th->host_tid || (by_id ? static_cast<uint64_t>(th->host_tid) : th->tsd) != key) continue;
      host_thread_times(th->host_tid, &user_us, &sys_us, &st);
      proc_threadinfo(out, user_us, sys_us, th == g_tls_th || (st == 'R' && !load(&th->stopped)), th->name);
      return true;
    }
    return false;
  }
  if (!key || key > 0x7fffffff) return false;
  const int tid = static_cast<int>(key);
  char path[96], comm[32] = {};
  auto read_comm = [&](int t, char* buf) {
    snprintf(path, sizeof path, "/proc/%d/task/%d/comm", host_pid, t);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t l = read(fd, buf, 31);
    close(fd);
    if (l > 0 && buf[l - 1] == '\n') --l;
    buf[l > 0 ? l : 0] = 0;
    return true;
  };
  if (!read_comm(tid, comm) || !strcmp(comm, kHostThreadName)) return false;
  // The main thread carries the program's name (proc.cpp, for ps): that is no name of its own.
  if (tid == host_pid && program && !strncmp(comm, program, 15)) comm[0] = 0;
  host_thread_times(tid, &user_us, &sys_us, &st, host_pid);
  proc_threadinfo(out, user_us, sys_us, st == 'R', comm);
  return true;
}

int thread_info_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count) {
  constexpr uint32_t kBasic = 3, kIdentifier = 4, kExtended = 5;
  const uint32_t need = flavor == kBasic ? 10 : flavor == kIdentifier ? 6 : flavor == kExtended ? 28 : 0;
  if (!need) return 4;  // KERN_INVALID_ARGUMENT, as XNU for a flavor it does not know
  if (*count < need) return 4;
  ThreadHost* th = live_find(port);
  if (!th) {
    ILOG(kMissing, "thread_info flavor %u: a thread of another process", flavor);
    return 4;
  }
  memset(out, 0, 4 * need);
  *count = need;
  if (flavor == kIdentifier) {
    // thread_selfid's id; the thread pointer (TPIDRRO_EL0); where libdispatch keeps the
    // thread's queue, at the offset bsdthread_register gave from that pointer.
    uint64_t v[3] = {static_cast<uint64_t>(th->host_tid), th->tsd,
                     th->tsd ? th->tsd + threads::g_reg.dispatch_queue_offset : 0};
    memcpy(out, v, sizeof v);
    return 0;
  }
  uint64_t user_us, sys_us;
  char st;
  host_thread_times(th->host_tid, &user_us, &sys_us, &st);
  // Running is the caller and a thread on a CPU; any other waits. A suspended thread waits
  // too (XNU's stands in a wait for its resume). A waiting thread has no kernel stack, which
  // XNU reports as TH_FLAGS_SWAPPED.
  bool running = th == g_tls_th || (st == 'R' && !load(&th->stopped));
  int32_t run_state = running ? 1 : 3;  // TH_STATE_RUNNING, TH_STATE_WAITING
  int32_t flags = running ? 0 : 1;
  int32_t policy = 1;  // POLICY_TIMESHARE
  if (flavor == kBasic) {
    int32_t v[10] = {static_cast<int32_t>(user_us / 1000000), static_cast<int32_t>(user_us % 1000000),
                     static_cast<int32_t>(sys_us / 1000000),  static_cast<int32_t>(sys_us % 1000000),
                     0 /*cpu_usage*/, policy, run_state, flags, load(&th->suspend_count), 0 /*sleep_time*/};
    memcpy(out, v, sizeof v);
    return 0;
  }
  // THREAD_EXTENDED_INFO: times in nanoseconds, then as the basic record, priorities (a
  // default thread's: 31, its ceiling 63) and the name.
  uint64_t t[2] = {user_us * 1000, sys_us * 1000};
  memcpy(out, t, sizeof t);
  int32_t v[8] = {0, policy, run_state, flags, 0, 31, 31, 63};
  memcpy(out + 4, v, sizeof v);
  memcpy(out + 12, th->name, sizeof th->name);
  return 0;
}

int thread_set_state_port(uint32_t port, uint32_t flavor, const uint32_t* in, uint32_t count) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  // A thread stopped in a system call is not set: the call's result would be written over
  // the new registers when it goes on. One waiting in an exception, or stopped outside a
  // call, is.
  if (th == g_tls_th || (!load(&th->exc_wait) && !load(&th->stopped))) {
    logf("ikernel: thread_set_state of thread %d, which does not stand outside a call", th->host_tid);
    return 5;
  }
  ucontext_t* uc = still_uc(th, "thread_set_state");
  if (!uc) return 5;
  if (!state_to_uc(uc, flavor, in, count)) {
    logf("ikernel: thread_set_state: flavor %u count %u", flavor, count);
    return 4;
  }
  if (th->tsd) uc->uc_mcontext.regs[18] = th->tsd;
  return 0;
}

// One handler's turn (exception_deliver): the message to `port`, a send right of the caller's
// that is let go here, and its answer. True where the handler took the exception.
bool exception_send(ThreadHost* th, ucontext_t* uc, int type, const int64_t* code, uint32_t port,
                    uint32_t behavior, uint32_t flavor) {
  const bool wide = behavior & 0x80000000u;  // MACH_EXCEPTION_CODES: 64-bit codes
  const uint32_t kind = behavior & 0xff;     // EXCEPTION_DEFAULT 1, _STATE 2, _STATE_IDENTITY 3
  alignas(8) uint8_t buf[1024] = {};
  uint32_t off = 24;
  auto put = [&](const void* p, uint32_t n) { memcpy(buf + off, p, n); off += n; };
  uint32_t state[2 + kStateWords] = {}, nstate = 0;
  bool ok = kind >= 1 && kind <= 3;
  if (ok && kind != 1) {
    nstate = sizeof state / 4;
    if (flavor == 5) nstate = 0;  // THREAD_STATE_NONE
    else ok = state_from_uc(uc, flavor, state, &nstate);
  }
  if (!ok) {
    logf("ikernel: exception %d of pid %d: a handler of behavior %#x flavor %u is not sent to", type,
         getpid(), behavior, flavor);
    ipc::port_deallocate(port);
    return false;
  }
  if (!th->thread_port || ipc::port_mod_refs(th->thread_port, 0 /*MACH_PORT_RIGHT_SEND*/, 1) != 0)
    th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
  const uint32_t thread_name = th->thread_port;
  if (kind != 2) {
    // The thread and the task, a send right each for the handler.
    const uint32_t two = 2;
    put(&two, 4);
    for (uint32_t name : {thread_name, static_cast<uint32_t>(ipc::kTaskName)}) {
      const uint32_t desc[3] = {name, 0, 19u << 16 /*MACH_MSG_TYPE_COPY_SEND, a port descriptor*/};
      put(desc, 12);
    }
  }
  const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  put(ndr, 8);
  const int32_t exception = type, ncode = 2;
  put(&exception, 4);
  put(&ncode, 4);
  if (wide) {
    put(code, 16);
  } else {
    const int32_t narrow[2] = {static_cast<int32_t>(code[0]), static_cast<int32_t>(code[1])};
    put(narrow, 8);
  }
  if (kind != 1) {
    put(&flavor, 4);
    put(&nstate, 4);
    put(state, 4 * nstate);
  }
  const uint32_t reply = ipc::port_allocate(1 /*MACH_PORT_RIGHT_RECEIVE*/);
  ipc::MsgArgs m{};
  m.options = 1 | 2;  // MACH_SEND_MSG | MACH_RCV_MSG
  m.bits = 19u | (21u << 8) /*COPY_SEND, MAKE_SEND_ONCE*/ | (kind != 2 ? 0x80000000u : 0);
  m.send_size = off;
  m.remote = port;
  m.local = reply;
  m.id = (wide ? 2405u : 2401u) + (kind - 1);
  m.buf = reinterpret_cast<uint64_t>(buf);
  m.rcv_size = sizeof buf;
  m.rcv_name = reply;
  trap::Ctx c{uc, th};
  call_enter(th, uc);
  __atomic_store_n(&th->exc_wait, 1, __ATOMIC_SEQ_CST);
  uint64_t r;
  do r = ipc::mach_msg(c, m);
  while (r == 0x10004005 /*MACH_RCV_INTERRUPTED*/ && !exec_stop_requested() && ((m.options = 2), true));
  if (exec_stop_requested()) threads::exit_for_exec();
  __atomic_store_n(&th->exc_wait, 0, __ATOMIC_SEQ_CST);
  ipc::port_mod_refs(reply, 1, -1);
  ipc::port_deallocate(port);
  ipc::port_deallocate(thread_name);
  // The answer: header, NDR, RetCode, and for the state behaviors flavor, count, new state.
  uint32_t rid, rsize, rcount = 0;
  int32_t ret = -1;
  memcpy(&rsize, buf + 4, 4);
  memcpy(&rid, buf + 20, 4);
  bool taken = r == 0 && rid == m.id + 100 && rsize >= 36;
  if (taken) memcpy(&ret, buf + 32, 4);
  taken = taken && ret == 0;
  if (taken && kind != 1 && nstate) {
    uint32_t rflavor = 0;
    if (rsize >= 44) {
      memcpy(&rflavor, buf + 36, 4);
      memcpy(&rcount, buf + 40, 4);
    }
    if (rsize < 44 || rcount > (rsize - 44) / 4 || rcount > sizeof state / 4) {
      taken = false;
    } else {
      memcpy(state, buf + 44, 4 * rcount);
      taken = state_to_uc(uc, rflavor, state, rcount);
      if (taken && th->tsd) uc->uc_mcontext.regs[18] = th->tsd;
    }
  }
  if (!taken) {
    logf("ikernel: exception %d of pid %d was not taken by its handler (send/receive %#llx, answer %d)",
         type, getpid(), static_cast<unsigned long long>(r), ret);
    // Out of the call without the pending signals' turn: the fault is reported as it stands.
    int32_t was = __atomic_exchange_n(&th->call_state, 0, __ATOMIC_SEQ_CST);
    if (was == 2 || load(&th->suspend_count) > 0) park(th, uc);
    th->in_call = nullptr;
    return false;
  }
  call_leave(th, uc);
  return true;
}

// A fault of a guest thread as a Mach exception: where the task has a handler for it
// (task_set_exception_ports), the thread sends the exception message XNU would (exc.defs and
// mach_exc.defs: exception_raise, _state, _state_identity, by the handler's behavior) and
// waits for the answer. An answer of success lets the thread go on, with the registers the
// answer carries where the behavior has them. True then; false where there is no handler or
// it does not take the exception, which is then the signal it was.
// Not here: the host's handlers (kept nowhere), the protected behaviors
// (EXCEPTION_IDENTITY_PROTECTED, EXCEPTION_STATE_IDENTITY_PROTECTED), and exceptions that are
// not faults (EXC_SOFTWARE, EXC_CRASH, EXC_RESOURCE, EXC_GUARD, EXC_CORPSE_NOTIFY).
// Whether nothing of the guest's is mapped where a SIGSEGV faulted (XNU's KERN_INVALID_ADDRESS)
// rather than a mapping refusing the access (KERN_PROTECTION_FAILURE). The guest's address
// range is reserved with no access as a whole, so Linux says SEGV_ACCERR in its holes too: vm's
// own record of what is mapped tells. (The fault is in guest code: this thread holds no vm lock.)
bool fault_unmapped(const siginfo_t* si) {
  if (si->si_code != SEGV_ACCERR) return true;
  const uint64_t a = reinterpret_cast<uint64_t>(si->si_addr) & ~(vm::kPage - 1);
  return vm::range_in_guest(a, vm::kPage) && vm::is_free(a, vm::kPage);
}

// The signal XNU turns a fault into when no Mach exception handler takes it, with its si_code
// (tests/abi/faultsignal, recorded on this Mac): a load or store where nothing is mapped is
// SIGSEGV (2), one the mapping's protection refuses, or past the page a mapped file ends in,
// SIGBUS (1); an undefined instruction SIGILL (2), a brk SIGTRAP (0). Linux tells the first two
// apart by SEGV_MAPERR and SEGV_ACCERR (its SIGBUS is a file's page past the end, or alignment).
int fault_darwin_signal(int sig, const siginfo_t* si, int* code) {
  switch (sig) {
    case SIGSEGV:
      if (!fault_unmapped(si)) return *code = 1, 10;
      return *code = 2, 11;
    case SIGBUS: return *code = 1, 10;
    case SIGILL: return *code = 2, 4;
    case SIGTRAP: return *code = 0, 5;
    case SIGFPE: return *code = si->si_code, 8;
    default: return 0;
  }
}

// The program's own handler for the signal a fault became (XNU's ux_exception, after the Mach
// exception handlers): called on a frame as any signal's, with the fault's address in si_addr;
// it may go on from there (siglongjmp, or a pc it changes in its context). False where the
// program has no handler, or has the signal blocked: XNU then takes the fault again and again
// for ever, ikernel ends the process with a crash report instead (tests/abi/deviations.txt).
bool fault_signal_deliver(int sig, siginfo_t* si, ucontext_t* uc) {
  ThreadHost* th = current_thread();
  if (!th || si->si_code <= 0) return false;
  int code = 0;
  const int dsig = fault_darwin_signal(sig, si, &code);
  if (!dsig) return false;
  const uint32_t bit = 1u << (dsig - 1);
  if (th->guest_sigmask & bit) return false;
  GuestSigAction act = g_guest_actions[dsig];
  if (act.handler <= 1 || !act.tramp) return false;
  if ((act.flags & kDarwinSaResethand) && g_sigact_lock.exchange(1, std::memory_order_acquire) == 0) {
    g_guest_actions[dsig] = {};
    g_sigact_lock.store(0, std::memory_order_release);
  }
  if (!deliver_guest_signal_frame(th, uc, dsig, act, nullptr, 0, th->guest_sigmask, true)) return false;
  // The frame's siginfo: the code and the address (the frame starts at the new sp).
  DarwinSigInfo info{};
  info.signo = dsig;
  info.code = code;
  // For an instruction, its own address (the frame left the pc in x30 for the trampoline).
  info.addr = sig == SIGILL || sig == SIGTRAP ? static_cast<uint64_t>(uc->uc_mcontext.regs[30])
                                              : reinterpret_cast<uint64_t>(si->si_addr);
  trap::copy_out(uc->uc_mcontext.sp + offsetof(DarwinSigFrame, si), &info, sizeof info);
  return true;
}

// The signal a process ends on when no handler took its fault, as XNU's: a protection fault
// is SIGBUS there, where Linux says SIGSEGV.
int fault_end_signal(int sig, const siginfo_t* si) {
  return sig == SIGSEGV && !fault_unmapped(si) ? SIGBUS : sig;
}

bool exception_deliver(int sig, siginfo_t* si, ucontext_t* uc) {
  ThreadHost* th = current_thread();
  if (!th || si->si_code <= 0 || load(&th->exc_wait)) return false;
  const uint64_t addr = reinterpret_cast<uint64_t>(si->si_addr);
  int type;
  int64_t code[2];
  switch (sig) {
    case SIGSEGV:  // EXC_BAD_ACCESS: KERN_INVALID_ADDRESS or KERN_PROTECTION_FAILURE, the address
      type = 1;
      code[0] = fault_unmapped(si) ? 1 : 2;
      code[1] = static_cast<int64_t>(addr);
      break;
    case SIGBUS:  // EXC_BAD_ACCESS: EXC_ARM_DA_ALIGN, or KERN_MEMORY_ERROR (a page that cannot be read in)
      type = 1;
      code[0] = si->si_code == BUS_ADRALN ? 0x101 : 10;
      code[1] = static_cast<int64_t>(addr);
      break;
    case SIGILL: {  // EXC_BAD_INSTRUCTION: EXC_ARM_UNDEFINED, the instruction
      type = 2;
      uint32_t insn = 0;
      trap::copy_in(&insn, uc->uc_mcontext.pc, 4);
      code[0] = 1;
      code[1] = insn;
      break;
    }
    case SIGTRAP:  // EXC_BREAKPOINT: EXC_ARM_BREAKPOINT, the pc
      type = 6;
      code[0] = 1;
      code[1] = static_cast<int64_t>(uc->uc_mcontext.pc);
      break;
    default:
      return false;
  }
  // A debugger first of all. Where it changed where the program goes on, that is done. (A brk of
  // the program's own it has seen by itself.)
  if (sig != SIGTRAP) {
    const uint64_t pc = uc->uc_mcontext.pc;
    const int dsig = type == 2 ? 4 : code[0] == 1 ? 11 : 10;
    if (debugger_told(uc, dsig, type, code[0], code[1]) && uc->uc_mcontext.pc != pc) return true;
  }
  // The thread's own handler first, then the task's, as XNU asks them: the next is asked
  // where one is not there or does not take the exception.
  for (int level = 0; level < 2; ++level) {
    uint32_t port = 0, behavior = 0, flavor = 0;
    if (level == 0) {
      behavior = th->exc[type].behavior;
      flavor = th->exc[type].flavor;
      port = ipc::right_name(th->exc[type].port);
    } else {
      ipc::exception_get(ipc::current_task(), type, &port, &behavior, &flavor);
    }
    if (port && exception_send(th, uc, type, code, port, behavior, flavor)) return true;
  }
  return false;
}

int thread_exception_set(uint32_t port, uint32_t mask, uint32_t name, uint32_t behavior, uint32_t flavor) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  for (int i = 1; i < 14; ++i) {
    if (!(mask & (1u << i))) continue;
    int kr = 0;
    uint32_t id = ipc::right_keep(name, &kr);
    if (kr) return kr;
    ipc::right_drop(th->exc[i].port);
    th->exc[i] = {id, behavior, flavor};
  }
  return 0;
}

int thread_exception_get(uint32_t port, int type, uint32_t* name, uint32_t* behavior, uint32_t* flavor,
                         uint32_t* port_id) {
  ThreadHost* th = live_find(port);
  *name = 0;
  if (!th || type < 1 || type >= 14) return 4;
  *behavior = th->exc[type].behavior;
  *flavor = th->exc[type].flavor;
  *name = ipc::right_name(th->exc[type].port);
  if (port_id) *port_id = *name ? th->exc[type].port : 0;
  return 0;
}

bool exec_stop_requested() {
  return g_tls_th && load(&g_tls_th->exec_stop);
}

// The table is also the acknowledgement: a thread leaves it only when it
// cannot return to guest code or access the old mappings again.
bool stop_exec_peers() {
  if (g_unregistered.load()) return false;
  const int pid = getpid();
  for (int pass = 0;; ++pass) {
    bool waiting = false;
    {
      RetiredHold h;
      for (auto& slot : g_live) {
        ThreadHost* th = slot.load(std::memory_order_acquire);
        if (!th || th == g_tls_th) continue;
        waiting = true;
        __atomic_store_n(&th->exec_stop, 1, __ATOMIC_RELEASE);
        // Interrupt host waits without SA_RESTART. A signal can land
        // between a waiter's last check and the wait, so retry until retired.
        syscall(SYS_tgkill, pid, th->host_tid, kExecSignal);
        if (pass == 1000) logf("ikernel: exec waiting for tid %d", th->host_tid);
      }
    }
    if (!waiting) return true;
    struct timespec delay{0, pass < 8 ? 50000 : 1000000};
    nanosleep(&delay, nullptr);
  }
}

void thread_retire() {
  ThreadHost* th = g_tls_th;
  if (!th) return;
  // Its exception handlers go with it (the block is the next new thread's).
  for (auto& x : th->exc) {
    ipc::right_drop(x.port);
    x = {};
  }
  th->exc_wait = 0;
  dump_signal_mask(SIG_BLOCK);
  if (load(&th->exec_stop) && th->thread_port && ipc::kobject_of(th->thread_port) == mig::Kobj::kThread) {
    ipc::kobject_destroy(th->thread_port);
    ipc::port_deallocate(th->thread_port);
  }
  RetiredHold h;
  live_remove(th);
  if (g_nretired == kMaxRetired) {
    // Full: give back the ones whose threads are gone.
    for (int i = 0; i < g_nretired;) {
      if (thread_gone(g_retired[i].tid)) {
        munmap(reinterpret_cast<void*>(g_retired[i].base), ThreadHost::kStackSize);
        g_retired[i] = g_retired[--g_nretired];
      } else {
        ++i;
      }
    }
  }
  if (g_nretired < kMaxRetired) g_retired[g_nretired++] = {reinterpret_cast<uint64_t>(th), static_cast<int32_t>(gettid())};
}

void threads_retired_reset() {
  // After fork: the list's lock may have been held by a thread that is not here. The
  // blocks listed are threads' of the parent, gone here: the next new threads take them.
  g_retired_lock.store(0);
  // The threads of the parent but this one are not here.
  for (auto& slot : g_live)
    if (slot.load() != g_tls_th) slot.store(nullptr);
  // The child's one thread is a new thread: it has none of the handlers of the thread that
  // forked (whose rights are the parent's to let go).
  g_unregistered.store(0);
  if (g_tls_th) {
    g_tls_th->exec_stop = 0;
    if (!live_has(g_tls_th)) live_add(g_tls_th);
    memset(g_tls_th->exc, 0, sizeof g_tls_th->exc);
  }
}

bool thread_registered(const ThreadHost* th) { return live_has(th); }

uint32_t live_threads(LiveThread* out, uint32_t max) {
  // Held while the blocks are read: a thread that ends meanwhile keeps its block (it is
  // neither unmapped nor given to a new thread) until this is let go.
  RetiredHold h;
  uint32_t n = 0;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || n >= max) continue;
    uint32_t port = __atomic_load_n(&th->thread_port, __ATOMIC_ACQUIRE);
    if (!port) continue;
    // The key of the port its name stands for now: thread_self_trap gives a thread that let go
    // of its port a new one. With the name gone, the key seen last still finds the port, if it
    // lives.
    uint64_t key = ipc::kobject_key(port, mig::Kobj::kThread);
    if (key)
      __atomic_store_n(&th->thread_port_key, key, __ATOMIC_RELEASE);
    else
      key = __atomic_load_n(&th->thread_port_key, __ATOMIC_ACQUIRE);
    if (key) out[n++] = {port, key};
  }
  return n;
}

ThreadHost* thread_prepare() {
  // 256 KiB, aligned to its size so the handler finds the block from sp.
  constexpr uint64_t kSize = ThreadHost::kStackSize;
  uint64_t base = take_retired();
  if (!base) {
    auto* raw = static_cast<uint8_t*>(mmap(nullptr, 2 * kSize, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (raw == MAP_FAILED) fatal("alt stack");
    base = (reinterpret_cast<uint64_t>(raw) + kSize - 1) & ~(kSize - 1);
    if (base > reinterpret_cast<uint64_t>(raw)) munmap(raw, base - reinterpret_cast<uint64_t>(raw));
    uint64_t end = reinterpret_cast<uint64_t>(raw) + 2 * kSize;
    if (end > base + kSize) munmap(reinterpret_cast<void*>(base + kSize), end - base - kSize);
  }
  auto* th = reinterpret_cast<ThreadHost*>(base);
  memset(th, 0, offsetof(ThreadHost, fast_q));
  th->fast_uc.uc_mcontext.fault_address = 0;
  th->magic = ThreadHost::kMagic;
  uint64_t x18;
  asm volatile("mov %0, x18" : "=r"(x18));
  th->host_x18 = x18;
  uint64_t tpidr;
  asm volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
  th->host_tpidr = tpidr;
  th->host_tid = static_cast<int32_t>(gettid());
  th->suspend_count = 0;
  th->stopped = 0;
  th->stopped_uc = nullptr;
  th->call_state = 0;
  th->pending_sigs = 0;
  th->sigsuspend_restore_mask = 0;
  th->sigsuspend_temp_mask = 0;
  th->has_sigsuspend_restore = 0;
  th->on_altstack = 0;
  th->altstack_sp = 0;
  th->altstack_size = 0;
  th->altstack_flags = kDarwinSsDisable;
  th->can_restart = 0;
  th->thread_port_key = 0;
  memset(th->name, 0, sizeof th->name);
  th->no_signals = 0;
  th->exec_stop = 0;
  g_tls_th = th;
  live_add(th);
  stack_t ss{};
  ss.ss_sp = reinterpret_cast<void*>(base + ThreadHost::kAltStackOffset);
  ss.ss_size = kSize - ThreadHost::kAltStackOffset;
  if (sigaltstack(&ss, nullptr) != 0) fatal("sigaltstack");
  dump_signal_mask(SIG_UNBLOCK);
  if (th->host_tid == getpid()) {
    th->guest_sigmask = read_host_sigmask_darwin();
  } else {
    // Non-leader threads inherit the creator's mask in host_thread_main (threads.cpp).
    th->guest_sigmask = 0;
  }
  // Apple's code signs pointers; with the address keys off every PAC* leaves the
  // pointer as it is and every AUT* passes, as the preprocessed cache expects.
  // A processor without PAuth has no keys (its PAC instructions trap: isa_compat.cpp); one
  // with them cannot run the cache with its keys on, which needs the key-control prctl
  // (Linux 5.13, or a backport such as Android 5.10 GKI) to turn off.
  if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0 && (getauxval(AT_HWCAP) & HWCAP_PACA))
    fatal("the processor has pointer authentication, and its keys cannot be turned off "
          "(PR_PAC_SET_ENABLED_KEYS needs Linux 5.13 or later, or a kernel with the backport)");
  return th;
}

ThreadHost* current_thread() {
  uint64_t sp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
  auto* th = reinterpret_cast<ThreadHost*>(sp & ~(ThreadHost::kStackSize - 1));
  return th->magic == ThreadHost::kMagic ? th : nullptr;
}

void log_guest_frames(uint64_t fp) {
  // Frame-pointer walk through guest frames.
  for (int i = 0; i < 32 && vm::in_guest(fp) && (fp & 7) == 0; ++i) {
    uint64_t next = reinterpret_cast<uint64_t*>(fp)[0], ret = reinterpret_cast<uint64_t*>(fp)[1];
    logf("  frame %2d %#llx", i, (unsigned long long)(ret & 0x0000007FFFFFFFFFull));
    if (next <= fp) break;
    fp = next;
  }
}

namespace {

// Reads guest memory that may not be mapped: false where any of it is not.
bool read_guest(uint64_t addr, void* out, size_t n) {
  iovec local = {out, n}, remote = {reinterpret_cast<void*>(addr), n};
  return process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(n);
}

// A C string of the guest's, for the log: up to cap - 1 bytes, as far as it can be read.
void read_guest_string(uint64_t addr, char* out, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    // To the end of the page, so that a string that ends before unmapped memory is read.
    size_t want = std::min<size_t>(cap - 1 - n, vm::kPage - (addr + n) % vm::kPage);
    if (!read_guest(addr + n, out + n, want)) break;
    if (void* nul = memchr(out + n, 0, want)) {
      n = static_cast<char*>(nul) - out;
      break;
    }
    n += want;
  }
  out[n] = 0;
  for (char* c = out; *c; ++c)
    if (*c == '\n') *c = ' ';
}

}  // namespace

// What the process's libraries left for the crash reporter: each image of the shared cache
// may have a __crash_info section (crashreporter_annotations_t: a version, then pointers to
// a message, a signature, a backtrace and a second message), where abort(), assertions,
// the Swift runtime, libdispatch and others put the reason before they stop the process.
// On a phone the reason is in the crash log; here it is logged with the fault.
void log_crash_messages() {
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2];  // imagesOffset, imagesCount
  if (!base || !read_guest(base + 0x1c0, images, sizeof images) || images[1] > 20000) return;
  for (uint32_t i = 0; i < images[1]; ++i) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    if (!read_guest(base + images[0] + i * sizeof info, &info, sizeof info)) return;
    uint32_t mh[8];  // mach_header_64: magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds
    if (!read_guest(info.address, mh, sizeof mh) || mh[0] != 0xfeedfacf || mh[5] > (1u << 20)) continue;
    static uint8_t cmds[1u << 16];
    const uint32_t size = std::min<uint32_t>(mh[5], sizeof cmds);
    if (!read_guest(info.address + sizeof mh, cmds, size)) continue;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= size; ++k) {
      uint32_t cmd, len;
      memcpy(&cmd, cmds + at, 4);
      memcpy(&len, cmds + at + 4, 4);
      if (len < 8 || len > size - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64, its sections after 72 bytes, 80 each
        uint32_t nsects;
        memcpy(&nsects, cmds + at + 64, 4);
        for (uint32_t n = 0; n < nsects && 72 + (n + 1) * 80ull <= len; ++n) {
          const uint8_t* sect = cmds + at + 72 + n * 80;
          if (strncmp(reinterpret_cast<const char*>(sect), "__crash_info", 16) != 0) continue;
          uint64_t addr, fields[5];
          memcpy(&addr, sect + 32, 8);
          if (!read_guest(addr, fields, sizeof fields)) continue;
          static const char* const kNames[] = {nullptr, "message", "signature", "backtrace", "message 2"};
          for (int f = 1; f < 5; ++f) {
            if (!fields[f]) continue;
            char text[1024], path[256];
            read_guest_string(fields[f], text, sizeof text);
            read_guest_string(base + info.path_offset, path, sizeof path);
            const char* name = strrchr(path, '/');
            if (text[0]) logf("  %s's %s: %s", name ? name + 1 : path, kNames[f], text);
          }
        }
      }
      at += len;
    }
  }
}

namespace {

// --probe: debugging breakpoints in guest code. A probe logs the registers when its
// address is reached, up to its hit limit. The instruction is put back to run; a second
// breakpoint on the next instruction re-arms the probe (not after a branch: one hit).
struct Probe {
  uint64_t addr;
  uint32_t orig, next_orig;
  int hits_left;
  bool armed, rearm_armed;
  int reg;         // -1, or: also log the 8 bytes at x[reg] + off
  int64_t off;
  int64_t off2;    // INT64_MIN, or: and the 8 bytes at that value + off2
};
Probe g_probes[64];
int g_nprobes = 0;
constexpr uint32_t kProbeBrk = 0xD420FA00, kRearmBrk = 0xD420FA20;  // brk #0x7d0 / #0x7d1

bool poke(uint64_t addr, uint32_t insn) { return vm::write_code(addr, &insn, 4); }

bool is_branch(uint32_t i) {
  return (i & 0x7C000000) == 0x14000000 ||  // b, bl
         (i & 0xFF000010) == 0x54000000 ||  // b.cond
         (i & 0x7E000000) == 0x34000000 ||  // cbz, cbnz
         (i & 0x7E000000) == 0x36000000 ||  // tbz, tbnz
         (i & 0xFE000000) == 0xD6000000;    // br, blr, ret (and the authenticated forms)
}

bool probe_hit(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    if (m.pc == p.addr && p.armed) {
      logf("probe %#llx tid %d: x0 %#llx x1 %#llx x2 %#llx x3 %#llx x8 %#llx x9 %#llx x19 %#llx x20 %#llx lr %#llx",
           (unsigned long long)p.addr, static_cast<int>(gettid()), (unsigned long long)m.regs[0],
           (unsigned long long)m.regs[1], (unsigned long long)m.regs[2], (unsigned long long)m.regs[3],
           (unsigned long long)m.regs[8], (unsigned long long)m.regs[9], (unsigned long long)m.regs[19],
           (unsigned long long)m.regs[20], (unsigned long long)m.regs[30]);
      if (p.reg >= 0) {
        uint64_t a = m.regs[p.reg] + p.off, v = 0, v2 = 0;
        if (vm::range_in_guest(a, 8)) memcpy(&v, reinterpret_cast<void*>(a), 8);
        if (p.off2 != INT64_MIN && vm::range_in_guest(v + p.off2, 8))
          memcpy(&v2, reinterpret_cast<void*>(v + p.off2), 8);
        logf("  [x%d+%#llx] = %#llx%s%#llx", p.reg, (unsigned long long)p.off, (unsigned long long)v,
             p.off2 != INT64_MIN ? " -> " : " ", (unsigned long long)v2);
      }
      poke(p.addr, p.orig);
      p.armed = false;
      if (--p.hits_left > 0 && !is_branch(p.orig)) {
        memcpy(&p.next_orig, reinterpret_cast<void*>(p.addr + 4), 4);
        p.rearm_armed = poke(p.addr + 4, kRearmBrk);
      }
      return true;
    }
    if (m.pc == p.addr + 4 && p.rearm_armed) {
      poke(p.addr + 4, p.next_orig);
      p.rearm_armed = false;
      p.armed = poke(p.addr, kProbeBrk);
      return true;
    }
  }
  return false;
}

namespace {

bool parse_maps_range(const char* line, uint64_t* lo_out, uint64_t* hi_out) {
  auto parse_hex = [](const char*& p, uint64_t* out) -> bool {
    uint64_t v = 0;
    bool any = false;
    while (*p) {
      char c = *p;
      uint64_t d = 0;
      if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
      else if (c >= 'a' && c <= 'f') d = static_cast<uint64_t>(10 + c - 'a');
      else if (c >= 'A' && c <= 'F') d = static_cast<uint64_t>(10 + c - 'A');
      else break;
      v = (v << 4) | d;
      any = true;
      ++p;
    }
    *out = v;
    return any;
  };
  const char* p = line;
  if (!parse_hex(p, lo_out) || *p != '-') return false;
  ++p;
  return parse_hex(p, hi_out) && (*p == ' ' || *p == '\t');
}

bool is_tweak_dylib_path(const char* path, const char** base_out) {
  if (!path) return false;
  if (strstr(path, "/MobileSubstrate/DynamicLibraries/") == nullptr &&
      strstr(path, "/TweakInject/") == nullptr) {
    return false;
  }
  size_t len = strlen(path);
  if (len <= 6 || strcmp(path + len - 6, ".dylib") != 0) return false;
  const char* base = strrchr(path, '/');
  base = base ? base + 1 : path;
  static const char* const kInfra[] = {
      "TweakInject.dylib",    "libinjector.dylib",      "libellekit.dylib",
      "libsubstrate.dylib",   "CydiaSubstrate.dylib",   "MobileSafety.dylib",
      "libhooker.dylib",      "libsubstitute.dylib",    "Substitute.dylib",
      "SubstrateLoader.dylib","SubstrateInserter.dylib","libobjc-trampolines.dylib",
      "libSandy.dylib",       "libSandySupport.dylib",
  };
  for (const char* inf : kInfra)
    if (strcmp(base, inf) == 0) return false;
  *base_out = base;
  return true;
}

void identify_tweak_culprit(uint64_t pc, uint64_t lr, uint64_t fp) {
  if (!proc::tweak_injected(proc::self_pid())) return;
  uint64_t addrs[66];
  int naddrs = 0;
  addrs[naddrs++] = pc & 0x0000007FFFFFFFFFull;
  addrs[naddrs++] = lr & 0x0000007FFFFFFFFFull;
  for (int i = 0; i < 64 && vm::in_guest(fp) && (fp & 7) == 0; ++i) {
    uint64_t pair[2] = {};
    if (!read_guest(fp, pair, sizeof pair)) break;
    addrs[naddrs++] = pair[1] & 0x0000007FFFFFFFFFull;
    if (pair[0] <= fp) break;
    fp = pair[0];
  }

  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;

  int best_idx = 9999;
  char best_name[128] = {};
  char loaded[240] = {};
  size_t loaded_len = 0;

  char buf[1024];
  char line[512];
  size_t linelen = 0;
  auto process_line = [&]() {
    line[linelen] = 0;
    uint64_t lo = 0, hi = 0;
    if (!parse_maps_range(line, &lo, &hi)) return;
    const char* p = strchr(line, '/');
    if (!p) return;
    const char* base = nullptr;
    if (!is_tweak_dylib_path(p, &base)) return;
    for (int i = 0; i < naddrs; ++i) {
      if (addrs[i] >= lo && addrs[i] < hi && i < best_idx) {
        best_idx = i;
        snprintf(best_name, sizeof best_name, "%s", base);
        break;
      }
    }
    if (strstr(loaded, base) == nullptr && loaded_len + strlen(base) + 3 < sizeof loaded) {
      if (loaded_len > 0) {
        loaded[loaded_len++] = ',';
        loaded[loaded_len++] = ' ';
      }
      size_t bl = strlen(base);
      memcpy(loaded + loaded_len, base, bl);
      loaded_len += bl;
      loaded[loaded_len] = 0;
    }
  };
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) {
    for (ssize_t i = 0; i < n; ++i) {
      if (buf[i] == '\n') {
        process_line();
        linelen = 0;
      } else if (linelen + 1 < sizeof line) {
        line[linelen++] = buf[i];
      }
    }
  }
  if (linelen > 0) process_line();
  close(fd);

  if (best_name[0]) {
    logf("ikernel: crash backtrace matched tweak %s (frame %d)", best_name, best_idx);
    proc::note_tweak_culprit(best_name, true);
  } else if (loaded[0]) {
    logf("ikernel: crash with loaded tweaks: %s", loaded);
    proc::note_tweak_culprit(loaded, false);
  }
}

}  // namespace

// What the host has mapped at a fault's address and beside it: a fault on memory that is
// there (a protection, a file shorter than its mapping) is told from one on memory that is not.
void log_mapping_at(uint64_t addr) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  static char buf[1 << 16];  // one fault is reported at a time (the process ends after)
  char prev[160] = "", line[160];
  size_t have = 0;
  int after = 0;
  bool found = false;
  for (;;) {
    ssize_t n = read(fd, buf + have, sizeof buf - have);
    if (n <= 0) break;
    have += static_cast<size_t>(n);
    size_t start = 0;
    for (size_t i = 0; i < have; ++i) {
      if (buf[i] != '\n') continue;
      size_t len = i - start < sizeof line - 1 ? i - start : sizeof line - 1;
      memcpy(line, buf + start, len);
      line[len] = 0;
      start = i + 1;
      unsigned long long lo = 0, hi = 0;
      if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
      if (after > 0) {
        logf("  map  %s", line);
        if (--after == 0) { close(fd); return; }
      } else if (!found && hi > addr) {
        found = true;
        if (prev[0]) logf("  map  %s", prev);
        logf("  map %c%s", lo <= addr ? '>' : ' ', line);
        after = 1;
      }
      memcpy(prev, line, sizeof prev);
    }
    memmove(buf, buf + start, have - start);
    have -= start;
    if (have == sizeof buf) have = 0;
  }
  close(fd);
}

void crash_report(int sig, siginfo_t* si, ucontext_t* uc, const char* why) {
  auto& m = uc->uc_mcontext;
  if (sig == SIGTRAP || sig == SIGSEGV) kevent::dump_recent();
  logf("ikernel: guest %s (%s pid %d): signal %d code %d pc %#llx lr %#llx sp %#llx fault %#llx", why,
       g_exe_path, proc::self_pid(), sig, si->si_code, (unsigned long long)m.pc, (unsigned long long)m.regs[30],
       (unsigned long long)m.sp, (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr));
  for (int i = 0; i < 30; i += 4)
    logf("  x%-2d %016llx x%-2d %016llx x%-2d %016llx x%-2d %016llx", i,
         (unsigned long long)m.regs[i], i + 1, (unsigned long long)m.regs[i + 1], i + 2,
         (unsigned long long)(i + 2 < 31 ? m.regs[i + 2] : 0), i + 3,
         (unsigned long long)(i + 3 < 31 ? m.regs[i + 3] : 0));
  if (sig == SIGSEGV || sig == SIGBUS) {
    log_mapping_at(reinterpret_cast<uint64_t>(si->si_addr));
    vm::log_held(reinterpret_cast<uint64_t>(si->si_addr));
  }
  log_guest_frames(m.regs[29]);
  identify_tweak_culprit(m.pc, m.regs[30], m.regs[29]);
  log_crash_messages();
}

// Apple implementation-defined system registers some cache code touches; emulated
// here because the host CPU has none of them.
bool emulate_sysreg(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  uint32_t insn;
  memcpy(&insn, reinterpret_cast<void*>(m.pc), 4);
  if ((insn & 0xFFD00000) != 0xD5100000) return false;  // MSR/MRS (op0=2/3)
  bool read = insn & (1u << 21);
  uint32_t reg = (insn >> 5) & 0xFFFF;
  uint32_t rt = insn & 31;
  uint64_t value = 0;
  switch (reg) {
    case 0xF78D:  // S3_6_C15_C1_5: SPRR/TPRO permission (JIT write protect): no-op
    case 0xDE85:  // S3_3_C13_C0_5: TPIDR2_EL0 (SME) when the host lacks it
      break;
    case 0xE7D6:  // S3_4_C15_C10_6: ACNTPCT_EL0
    case 0xE7D5:  // S3_4_C15_C10_5
      value = commpage::absolute_time() - *reinterpret_cast<const uint64_t*>(vm::kCommpage + 0x88);
      break;
    default:
      return false;
  }
  if (read && rt != 31) m.regs[rt] = value;
  m.pc += 4;
  return true;
}

// A line of a dump of the threads: to the log, and to the file `carryseed stacks` reads
// where it asked for one (fd >= 0).
void dump_line(int fd, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void dump_line(int fd, const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > static_cast<int>(sizeof buf) - 2) n = sizeof buf - 2;
  buf[n++] = '\n';
  ssize_t ignored = write(kLogFd, buf, n);
  if (fd >= 0) ignored = write(fd, buf, n);
  (void)ignored;
}

// The frame of code at addr: "IMAGE + 0xOFFSET", as a crash report names it, else the address.
void dump_frame(int fd, int i, uint64_t addr) {
  char where[256];
  if (crashreport::name_address(addr, where, sizeof where))
    dump_line(fd, "  frame %2d %#llx %s", i, (unsigned long long)addr, where);
  else
    dump_line(fd, "  frame %2d %#llx", i, (unsigned long long)addr);
}

// kDumpSignal. The thread the process's signal reaches sends it on to each of the others,
// one at a time so that their lines do not mix, and then answers for itself. Each frame is
// named by its image. The lines go to the log; where the panel asked for them
// (/private/var/idroid/stacks/HOSTPID.txt exists: `carryseed stacks`), to that file too.
void dump_guest_threads(siginfo_t* si, ucontext_t* uc) {
  int saved = errno;
  int self = static_cast<int>(gettid());
  char file[1024];
  snprintf(file, sizeof file, "%s/private/var/idroid/stacks/%d.txt", path::root(), static_cast<int>(syscall(SYS_getpid)));
  int fd = open(file, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW);
  if (si->si_code == SI_USER) {
    crashreport::begin_naming();
    int dir = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char buf[4096];
    for (long n; dir >= 0 && (n = syscall(SYS_getdents64, dir, buf, sizeof buf)) > 0;) {
      for (long at = 0; at < n;) {
        // linux_dirent64: ino, off, reclen (u16 at 16), type, name (at 19)
        uint16_t len;
        memcpy(&len, buf + at + 16, 2);
        int tid = atoi(buf + at + 19);
        at += len;
        if (tid <= 0 || tid == self) continue;
        if (syscall(SYS_tgkill, syscall(SYS_getpid), tid, kDumpSignal) == 0) {
          struct timespec ts = {0, 20 * 1000 * 1000};
          nanosleep(&ts, nullptr);
        }
      }
    }
    if (dir >= 0) close(dir);
  }
  ThreadHost* th = current_thread();
  ucontext_t* g = vm::in_guest(uc->uc_mcontext.pc) ? uc : th ? th->in_call : nullptr;
  // The main thread's id is the process's.
  const char* main = self == static_cast<int>(syscall(SYS_getpid)) ? " main" : "";
  if (!g) {
    dump_line(fd, "ikernel: thread %d%s (%s pid %d): not in guest code", self, main, g_exe_path, proc::self_pid());
  } else {
    auto& m = g->uc_mcontext;
    dump_line(fd, "ikernel: thread %d%s (%s pid %d): %s pc %#llx lr %#llx x16 %lld x0 %#llx x1 %#llx x2 %#llx", self, main,
              g_exe_path, proc::self_pid(), g == uc ? "running" : "in a call", (unsigned long long)m.pc,
              (unsigned long long)m.regs[30], (long long)m.regs[16], (unsigned long long)m.regs[0],
              (unsigned long long)m.regs[1], (unsigned long long)m.regs[2]);
    constexpr uint64_t kBits = 0x0000007FFFFFFFFFull;
    int i = 0;
    dump_frame(fd, i++, m.pc & kBits);
    // In a function's first instructions the return address is still only in lr.
    uint64_t fp = m.regs[29];
    const uint64_t lr = m.regs[30] & kBits;
    if (vm::in_guest(fp) && (fp & 7) == 0 && (reinterpret_cast<uint64_t*>(fp)[1] & kBits) != lr && vm::in_guest(lr))
      dump_frame(fd, i++, lr);
    for (; i < 48 && vm::in_guest(fp) && (fp & 7) == 0; ++i) {
      uint64_t next = reinterpret_cast<uint64_t*>(fp)[0], ret = reinterpret_cast<uint64_t*>(fp)[1] & kBits;
      if (!ret) break;
      dump_frame(fd, i, ret);
      if (next <= fp) break;
      fp = next;
    }
  }
  if (fd >= 0) close(fd);
  errno = saved;
}

}  // namespace

// For the crash report of a process that is about to end (crashreport.cpp): the other threads
// are stopped the way thread_suspend_port stops one, and never resumed. A thread in a system
// call answers at once with the call's registers; one in guest code stops in kSuspendSignal's
// handler; one that is on its way into or out of a call is asked again until the time is up,
// and is left out if it has not stopped by then. Their register blocks are read as memory that
// may be gone (a thread may end meanwhile).
uint32_t stop_threads_for_report(ReportThread* out, uint32_t max, int budget_ms, uint64_t* self_id) {
  static ThreadHost* asked[kMaxLive];  // (one report a process: crashreport.cpp sees to that)
  const int self_tid = static_cast<int>(gettid());
  *self_id = g_tls_th && g_tls_th->guest_tid ? g_tls_th->guest_tid : static_cast<uint64_t>(self_tid);
  const pid_t pid = static_cast<pid_t>(syscall(SYS_getpid));
  for (int i = 0; i < kMaxLive; ++i) {
    ThreadHost* th = g_live[i].load(std::memory_order_acquire);
    asked[i] = nullptr;
    if (!th || th == g_tls_th || th->host_tid == self_tid) continue;
    __atomic_fetch_add(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
    asked[i] = th;
  }
  uint32_t n = 0;
  for (int waited = 0;; waited += 2) {
    bool waiting = false;
    for (int i = 0; i < kMaxLive && n < max; ++i) {
      ThreadHost* th = asked[i];
      if (!th) continue;
      if (g_live[i].load(std::memory_order_acquire) != th) {  // it ended
        asked[i] = nullptr;
        continue;
      }
      ucontext_t* uc = nullptr;
      int32_t in = 1;
      if (load(&th->stopped)) {
        uc = th->stopped_uc;
      } else if (__atomic_compare_exchange_n(&th->call_state, &in, 2, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ||
                 in == 2) {
        uc = __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
      } else {
        if (syscall(SYS_tgkill, pid, th->host_tid, kSuspendSignal) != 0 && errno == ESRCH) asked[i] = nullptr;
        else waiting = true;
        continue;
      }
      asked[i] = nullptr;
      // regs[31], sp, pc: 33 words from mcontext_t's regs.
      uint64_t r[33];
      if (!uc || !read_guest(reinterpret_cast<uint64_t>(&uc->uc_mcontext.regs[0]), r, sizeof r)) continue;
      ReportThread& t = out[n++];
      t.id = th->guest_tid ? th->guest_tid : static_cast<uint64_t>(th->host_tid);
      t.fp = r[29];
      t.lr = r[30];
      t.sp = r[31];
      t.pc = r[32];
    }
    if (!waiting || waited >= budget_ms || n >= max) break;
    struct timespec ts = {0, 2 * 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
  return n;
}

bool guest_signal_is_default(int dsig) {
  if (dsig < 1 || dsig > 31) return false;
  if (g_guest_actions[dsig].handler != 0) return false;
  // A signal the process was started ignoring is ignored on the host with no record here.
  if (is_deliverable_darwin_sig(dsig)) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    struct sigaction cur{};
    if (lsig > 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN) return false;
  }
  return true;
}

extern "C" ThreadHost* idroid_thread_host_for_enter() {
  // Always prefer host TLS (set in thread_prepare): calling current_thread() from a
  // regular bionic pthread stack could probe its guard page at (sp & ~(256KiB - 1)).
  if (g_tls_th) return g_tls_th;
  return current_thread();
}

extern "C" void idroid_fast_svc_dispatch(ThreadHost* th, ucontext_t* uc) {
  call_enter(th, uc);
  trap::dispatch(uc);
  call_leave(th, uc);
}

extern "C" void idroid_signal_dispatch(int sig, siginfo_t* si, void* ctx) {
  if (sig == kExecSignal) {
    // Only user code is safe to abandon here. Kernel code may own locks
    // or waiter records and must unwind to its next cancellation point.
    if (vm::in_guest(static_cast<ucontext_t*>(ctx)->uc_mcontext.pc) && exec_stop_requested()) threads::exit_for_exec();
    return;
  }
  // The interrupted code's errno, which what runs here (on_remote_fault's open and mmap, say)
  // would otherwise change under it.
  struct KeepErrno {
    int e = errno;
    ~KeepErrno() { errno = e; }
  } keep_errno;
  auto* uc = static_cast<ucontext_t*>(ctx);
  uint64_t pc = uc->uc_mcontext.pc;
  if (sig == kDumpSignal) {
    dump_guest_threads(si, uc);
    return;
  }
  if (sig == kSuspendSignal) {
    // thread_suspend_port: in guest code the thread stands here; in a call the suspender
    // takes the call's registers (call_state); elsewhere (on the way in or out of a call)
    // the suspender sends again.
    ThreadHost* th = current_thread();
    if (th && vm::in_guest(pc)) stop_if_suspended(th, uc);
    return;
  }
  if (int dsig = deliverable_linux_to_darwin(sig)) {
    if (g_sig_watched.load(std::memory_order_relaxed) & (1u << (dsig - 1))) {
      if (!si || si->si_code != SI_QUEUE || si->si_pid != getpid()) note_signal_posted(dsig);
      // Ignored by the guest (it reached here only to be counted).
      if (dsig != 20 && g_guest_actions[dsig].handler == 1) return;
    }
    // Capture guest sender PID before signalling autoreap, so deferred delivery still sees
    // the child's guest PID even if automatic reaping retires its Proc slot first.
    const int32_t sender_pid = translate_sender_pid(si);
    if (dsig == 20 /*SIGCHLD*/ && g_sigchld_autoreap.load(std::memory_order_acquire)) {
      __atomic_store_n(&g_need_reap_children, 1, __ATOMIC_RELEASE);
    }
    ThreadHost* th = current_thread();
    if (!th) th = g_tls_th;
    if (vm::in_guest(pc) && th && g_sigact_lock.exchange(1, std::memory_order_acquire) == 0) {
      GuestSigAction act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        signal(sig, SIG_DFL);
      }
      g_sigact_lock.store(0, std::memory_order_release);
      if (act.handler > 1 && act.tramp) {
        uint32_t saved_mask = th->guest_sigmask;
        if (deliver_guest_signal_frame(th, uc, dsig, act, si, sender_pid, saved_mask, true)) return;
      }
      return;
    }
    if (dsig == 20 && g_sigchld_autoreap.load(std::memory_order_acquire) &&
        !g_sigchld_caught.load(std::memory_order_acquire)) {
      return;
    }
    if (si) g_pending_siginfo[dsig] = *si;
    g_pending_sender_pid[dsig] = sender_pid;
    uint32_t bit = 1u << (dsig - 1);
    if (th) __atomic_fetch_or(&th->pending_sigs, bit, __ATOMIC_RELEASE);
    else __atomic_fetch_or(&g_pending_guest_sigs, bit, __ATOMIC_RELEASE);
    return;
  }
  // Past a mapped file's end, in the guest page it ends in: zeros.
  if (sig == SIGBUS && si->si_code == BUS_ADRERR && mapeof::on_fault(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A write into memory that is being made shareable: it waited, and goes again.
  if (sig == SIGSEGV && vm::write_held(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // Lazily realize a cross-task mach_vm_map / mach_vm_remap published into this task.
  if (sig == SIGSEGV && memobj::on_remote_fault(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A write into a write-protected CoW snapshot range: restore writability and retry.
  if (sig == SIGSEGV &&
      memobj::handle_write_fault(sig, si->si_code, pc, reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A fault accessing a guest word in store32 or cas32 returns -1.
  if ((sig == SIGSEGV || sig == SIGBUS) &&
      pc >= reinterpret_cast<uint64_t>(idroid_guest_word_fault_lo) &&
      pc < reinterpret_cast<uint64_t>(idroid_guest_word_fault_hi)) {
    uc->uc_mcontext.pc = reinterpret_cast<uint64_t>(idroid_guest_word_recover);
    return;
  }
  // A bad guest branch can fault on instruction fetch outside the guest
  // address range. A host signal handler or syscall uses a host stack.
  const bool bad_guest_fetch = (sig == SIGBUS || sig == SIGSEGV) && si->si_code > 0 &&
      pc == reinterpret_cast<uint64_t>(si->si_addr) && vm::in_guest(uc->uc_mcontext.sp) &&
      current_thread() && !current_thread()->in_call;
  if (!vm::in_guest(pc) && !bad_guest_fetch) {
    // A fault in the kernel itself: report and die with the default action.
    logf("ikernel: host fault signal %d pc %#llx lr %#llx addr %#llx (%s)", sig, (unsigned long long)pc,
         (unsigned long long)uc->uc_mcontext.regs[30],
         (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr), g_exe_path);
    // Host frame chain (symbolize with llvm-addr2line -e build/linux/ikernel).
    uint64_t fp = uc->uc_mcontext.regs[29];
    for (int i = 0; i < 12 && fp && !(fp & 7); ++i) {
      uint64_t f[2];
      memcpy(f, reinterpret_cast<void*>(fp), 16);
      logf("  host frame %d %#llx", i, (unsigned long long)f[1]);
      if (f[0] <= fp) break;
      fp = f[0];
    }
    if (si->si_code <= 0) {
      // Sent by kill(1): dump guest stacks of threads waiting in syscalls and recent kevents.
      for (auto& slot : g_live) {
        ThreadHost* lt = slot.load(std::memory_order_acquire);
        if (!lt) continue;
        ucontext_t* guc = lt->in_call;
        if (guc && vm::in_guest(guc->uc_mcontext.pc)) {
          logf("  guest tid %d pc %#llx lr %#llx", lt->host_tid,
               (unsigned long long)guc->uc_mcontext.pc,
               (unsigned long long)guc->uc_mcontext.regs[30]);
          log_guest_frames(guc->uc_mcontext.regs[29]);
        }
      }
      kevent::dump_recent();
    }
    signal(sig, SIG_DFL);
    return;
  }
  proc::stay_if_ending();  // (nor does a fault of such a thread count)
  switch (sig) {
    case SIGSYS: {
      ThreadHost* th = current_thread();
      if (th) call_enter(th, uc);
      trap::dispatch(uc);
      if (th) {
        call_leave(th, uc);
        // rt_sigreturn replaces the live mask even if the syscall changed
        // it. Restore the same delivery rules as the fast syscall path.
        apply_darwin_mask_to_sigset(delivery_mask(th, th->guest_sigmask), &uc->uc_sigmask);
      }
      return;
    }
    case SIGILL:
      if (si->si_code == ILL_ILLOPC && isa_compat::emulate(uc)) return;
      if (emulate_sysreg(uc)) return;
      if (exception_deliver(sig, si, uc)) return;
      if (fault_signal_deliver(sig, si, uc)) return;
      crash_report(sig, si, uc, "illegal instruction");
      break;
    case SIGTRAP:
      {
        uint32_t instruction = 0;
        memcpy(&instruction, reinterpret_cast<void*>(uc->uc_mcontext.pc), 4);
        if ((instruction & 0xfffffc1fu) == 0xd420fc00u) {
          const unsigned rt = (instruction >> 5) & 31;
          ThreadHost* th = current_thread();
          if (th && rt != 31) uc->uc_mcontext.regs[rt] = th->tsd;
          uc->uc_mcontext.pc += 4;
          return;
        }
      }
      if (probe_hit(uc)) return;
      if (exception_deliver(sig, si, uc)) return;
      if (fault_signal_deliver(sig, si, uc)) return;
      crash_report(sig, si, uc, "breakpoint (brk)");
      break;
    default:
      if (exception_deliver(sig, si, uc)) return;
      if (fault_signal_deliver(sig, si, uc)) return;
      crash_report(sig, si, uc, "fault");
      break;
  }
  crashreport::write_fault(sig, si, uc);
  trap::guest_crashed(fault_end_signal(sig, si));
}

void probe_add(uint64_t addr, int hits, int reg, int64_t off, int64_t off2) {
  if (g_nprobes < 64) g_probes[g_nprobes++] = {addr, 0, 0, hits, false, false, reg, off, off2};
}

bool g_probes_on = false;
std::atomic<uint32_t> g_probe_traps{0};
uint32_t g_probe_after = 2000;  // --probe-after N: arm at the program's Nth trap
extern int g_npokes;
void probes_arm();
void probes_enable(bool on) {
  g_probes_on = on;
  g_probe_traps = 0;  // counted from this program's start
}
bool probes_configured() { return g_nprobes > 0 || g_npokes > 0; }
void probe_tick() {
  if (g_probes_on && (g_nprobes || g_npokes) && g_probe_traps.fetch_add(1) == g_probe_after) probes_arm();
}

// --poke ADDR=INSN: an instruction written over guest code (experiments before a patch
// goes into tools/fwprep/cache.go); applied with the probes.
struct Poke { uint64_t addr; uint32_t insn; };
Poke g_pokes[16];
int g_npokes = 0;
void poke_add(uint64_t addr, uint32_t insn) {
  if (g_npokes < 16) g_pokes[g_npokes++] = {addr, insn};
}

void probes_arm() {
  for (int k = 0; k < g_npokes; ++k)
    logf("ikernel: poke %#llx = %#x: %s", (unsigned long long)g_pokes[k].addr, g_pokes[k].insn,
         poke(g_pokes[k].addr, g_pokes[k].insn) ? "done" : "cannot write");
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    memcpy(&p.orig, reinterpret_cast<void*>(p.addr), 4);
    p.armed = poke(p.addr, kProbeBrk);
    logf("ikernel: probe %#llx (%#x): %s", (unsigned long long)p.addr, p.orig, p.armed ? "armed" : "cannot write");
  }
}

void install_signal_handlers() {
  isa_compat::init();
  struct sigaction sa{};
  sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for (int s : {SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE})
    if (sigaction(s, &sa, nullptr) != 0) fatal("sigaction %d", s);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  if (sigaction(kExecSignal, &sa, nullptr) != 0) fatal("sigaction %d", kExecSignal);
  sa.sa_flags |= SA_NODEFER | SA_RESTART;
  if (sigaction(kDumpSignal, &sa, nullptr) != 0) fatal("sigaction %d", kDumpSignal);
  if (sigaction(kSuspendSignal, &sa, nullptr) != 0) fatal("sigaction %d", kSuspendSignal);
  dump_signal_mask(SIG_BLOCK);
}

int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr) {
  if (dsig < 1 || dsig > 31) return d::EINVAL_;
  if (nsa_addr && (dsig == 9 || dsig == 17)) return d::EINVAL_;
  if (osa_addr && !vm::range_in_guest(osa_addr, 16)) return d::EFAULT_;
  if (nsa_addr && !vm::range_in_guest(nsa_addr, 24)) return d::EFAULT_;

  GuestSigAction old_act{};
  GuestSigAction new_act{};
  if (nsa_addr) {
    const auto* src = reinterpret_cast<const uint8_t*>(nsa_addr);
    memcpy(&new_act.handler, src + 0, 8);
    memcpy(&new_act.tramp, src + 8, 8);
    memcpy(&new_act.mask, src + 16, 4);
    memcpy(&new_act.flags, src + 20, 4);
    new_act.mask &= ~kUncatchableDarwinMask;
  }

  {
    SigActHold h;
    old_act = g_guest_actions[dsig];
    if (old_act.handler == 0 && is_deliverable_darwin_sig(dsig)) {
      int lsig = proc::darwin_signal_to_linux(dsig);
      struct sigaction cur{};
      if (lsig > 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN)
        old_act.handler = 1;
    }
    if (nsa_addr) {
      g_guest_actions[dsig] = new_act;
      if (is_deliverable_darwin_sig(dsig)) {
        int lsig = proc::darwin_signal_to_linux(dsig);
        if (lsig > 0) {
          struct sigaction sa{};
          sigemptyset(&sa.sa_mask);
          // XNU forgets a signal the process ignores as it is sent. The host keeps one a thread
          // blocks whatever the action is, so where the action stops ignoring the signal the
          // host is made to forget what it kept, before sigwait or a handler could take it: an
          // action that ignores, set anew, drops what is pending for every thread. (For SIGCHLD
          // that is the default; the host must never have SIG_IGN for it, see below.)
          if (sigwait::ignores(dsig, old_act.handler, false) && !sigwait::ignores(dsig, new_act.handler, false)) {
            sa.sa_handler = dsig == 20 /*SIGCHLD*/ ? SIG_DFL : SIG_IGN;
            sigaction(lsig, &sa, nullptr);
            sa = {};
            sigemptyset(&sa.sa_mask);
          }
          if (dsig == 20 /*SIGCHLD*/) {
            bool autoreap = (new_act.handler == 1) || ((new_act.flags & kDarwinSaNocldwait) != 0);
            bool caught = (new_act.handler > 1 && new_act.tramp && vm::in_guest(new_act.tramp));
            g_sigchld_autoreap.store(autoreap, std::memory_order_release);
            g_sigchld_caught.store(caught, std::memory_order_release);
            if (autoreap) __atomic_store_n(&g_need_reap_children, 1, __ATOMIC_RELEASE);
            // Never forward SIG_IGN or SA_NOCLDWAIT on SIGCHLD to Linux: kernel auto-reaping
            // would bypass ikernel's waitpid cleanup and leak shared Proc table slots.
            // When SIGCHLD is not caught by the guest (SIG_DFL, SIG_IGN, or SIG_DFL|SA_NOCLDWAIT),
            // keep Linux SIG_DFL so exiting children never interrupt blocking syscalls (read,
            // poll, select, pselect, nanosleep, ...) with EINTR; ikernel reaps zombies internally.
            if (!caught) {
              sa.sa_handler = SIG_DFL;
              if (new_act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
              sigaction(lsig, &sa, nullptr);
            } else {
              sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
              sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
              if (new_act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
              if (new_act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
              apply_darwin_mask_to_sigset(new_act.mask, &sa.sa_mask);
              sigaction(lsig, &sa, nullptr);
            }
          } else if (new_act.handler == 1 && (g_sig_watched.load() & (1u << (dsig - 1)))) {
            install_counting_handler(lsig);
          } else if (new_act.handler == 0 || new_act.handler == 1) {
            sa.sa_handler = (new_act.handler == 1) ? SIG_IGN : SIG_DFL;
            sigaction(lsig, &sa, nullptr);
          } else if (new_act.tramp && vm::in_guest(new_act.tramp)) {
            // Do not set Linux SA_RESTART: caught signals must interrupt blocking host
            // syscalls so call_leave delivers the guest handler immediately; eligible
            // syscalls with guest SA_RESTART are rewound in deliver_pending_guest_signal.
            sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
            sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
            if (new_act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
            apply_darwin_mask_to_sigset(new_act.mask, &sa.sa_mask);
            sigaction(lsig, &sa, nullptr);
          }
        }
      }
    }
  }

  if (osa_addr) {
    auto* dst = reinterpret_cast<uint8_t*>(osa_addr);
    memset(dst, 0, 16);
    memcpy(dst + 0, &old_act.handler, 8);
    memcpy(dst + 8, &old_act.mask, 4);
    memcpy(dst + 12, &old_act.flags, 4);
  }
  return 0;
}

void watch_guest_signal(int dsig) {
  if (dsig < 1 || dsig > 31) return;
  uint32_t bit = 1u << (dsig - 1);
  if (g_sig_watched.fetch_or(bit) & bit) return;
  if (dsig == 20 || !is_deliverable_darwin_sig(dsig)) return;  // SIGCHLD keeps its own handling
  int lsig = proc::darwin_signal_to_linux(dsig);
  if (lsig <= 0) return;
  SigActHold h;
  struct sigaction cur{};
  bool ignored = g_guest_actions[dsig].handler == 1 ||
                 (g_guest_actions[dsig].handler == 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN);
  if (ignored) {
    g_guest_actions[dsig].handler = 1;
    install_counting_handler(lsig);
  }
}

uint32_t guest_signal_posts(int dsig) {
  return dsig >= 1 && dsig <= 31 ? g_sig_posts[dsig].load(std::memory_order_acquire) : 0;
}

std::atomic<uint32_t>* guest_signal_posts_word() { return &g_sig_posts_word; }

int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr) {
  if (set_addr && !vm::range_in_guest(set_addr, 4)) return d::EFAULT_;
  if (set_addr && how != 1 && how != 2 && how != 3) return d::EINVAL_;
  uint32_t old = th ? th->guest_sigmask : read_host_sigmask_darwin();
  // XNU does not say that the old mask could not be written.
  if (oset_addr && vm::range_in_guest(oset_addr, 4)) idroid_guest_store32(reinterpret_cast<void*>(oset_addr), old);
  if (set_addr) {
    uint32_t dmask = 0;
    memcpy(&dmask, reinterpret_cast<const void*>(set_addr), 4);
    dmask &= ~kUncatchableDarwinMask;
    uint32_t next = old;
    if (how == 1 /*SIG_BLOCK*/) next = old | dmask;
    else if (how == 2 /*SIG_UNBLOCK*/) next = old & ~dmask;
    else next = dmask;
    if (th) th->guest_sigmask = next;
    sync_host_sigmask(next);
  }
  return 0;
}

int guest_sigsuspend(ThreadHost* th, uint32_t dmask) {
  dmask = delivery_mask(th, dmask & ~kUncatchableDarwinMask);
  const uint32_t old_dmask = th ? th->guest_sigmask : read_host_sigmask_darwin();
  // Block all deliverable host signals before checking pending bits so a signal arriving
  // right before ::sigsuspend cannot be queued without waking the wait (lost wakeup).
  sigset_t all_deliv{}, saved_lmask{}, lmask{};
  sigemptyset(&all_deliv);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&all_deliv, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &all_deliv, &saved_lmask);
  lmask = saved_lmask;
  apply_darwin_mask_to_sigset(dmask, &lmask);

  for (;;) {
    if (__atomic_exchange_n(&g_need_reap_children, 0, __ATOMIC_ACQ_REL) ||
        (g_sigchld_autoreap.load(std::memory_order_acquire) &&
         !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
      proc::reap_auto_reaped_children();
    }
    uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
    uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
    if (((th_pend | gl_pend) & ~dmask) != 0) {
      if (th) {
        th->sigsuspend_restore_mask = old_dmask;
        th->sigsuspend_temp_mask = dmask;
        th->has_sigsuspend_restore = 1;
      }
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      return d::EINTR_;
    }
    if (exec_stop_requested()) {
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      return d::EINTR_;
    }
    ::sigsuspend(&lmask);
  }
}

// __sigwait(set, sig) and __sigwait_nocancel: the thread takes a pending signal of the set, or
// sleeps until one comes, and is told its number. The rules and the wait itself are
// kernel/sigwait.h's; here is what they need of ikernel. A Darwin errno, or 0.
int guest_sigwait(ThreadHost* th, uint64_t set_addr, uint64_t sig_addr) {
  // XNU's order: no set at all is EINVAL, one that cannot be read EFAULT, and one that is empty
  // once SIGKILL and SIGSTOP are out of it EINVAL again.
  if (!set_addr) return d::EINVAL_;
  uint32_t set = 0;
  if (!trap::copy_in(&set, set_addr, sizeof set)) return d::EFAULT_;
  set = sigwait::waited(set);
  if (!set) return d::EINVAL_;

  struct Env {
    // A fault signal and the ones with no host number never wait with the host.
    int linux_of(int dsig) const {
      return is_deliverable_darwin_sig(dsig) ? proc::darwin_signal_to_linux(dsig) : 0;
    }
    bool ignored(int dsig) const {
      uint64_t handler;
      {
        SigActHold h;
        handler = g_guest_actions[dsig].handler;
      }
      struct sigaction cur{};
      const int lsig = linux_of(dsig);
      const bool host_ignores =
          handler == 0 && lsig > 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN;
      return sigwait::ignores(dsig, handler, host_ignores);
    }
    // A signal of ikernel's own (a suspension, a dump) only has the wait look again; a thread
    // of a process that ends stays here.
    bool interrupted() const {
      proc::stay_if_ending();
      return exec_stop_requested();
    }
    // A SIGCHLD taken here never reaches ikernel's handler, which is what asks for the children
    // of a process that does not wait for them to be collected.
    void dequeued(int dsig) const {
      if (dsig == 20 /*SIGCHLD*/ && g_sigchld_autoreap.load(std::memory_order_acquire))
        proc::reap_auto_reaped_children();
    }
  } env;

  // Blocked on the host before the look for what is pending, as guest_sigsuspend does and for
  // the same reason; and all of them, not the set alone, because XNU blocks every signal outside
  // the set while the thread waits (sigwait::take). The guest's own mask stays as it is.
  sigset_t all_deliv, saved_lmask;
  sigemptyset(&all_deliv);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&all_deliv, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &all_deliv, &saved_lmask);
  int dsig = sigwait::take(set, th ? &th->pending_sigs : nullptr, &g_pending_guest_sigs, env);
  // What came meanwhile and is open in the thread's own mask is delivered from here on.
  pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
  if (dsig < 0) return d::err(-dsig);
  if (dsig == 0) return d::EINTR_;
  // The signal is taken by now, as in XNU: a number that cannot be written is EFAULT with the
  // signal gone.
  if (sig_addr && !trap::copy_out(sig_addr, &dsig, sizeof dsig)) return d::EFAULT_;
  return 0;
}

// sigpending: what waits for the thread's mask, the guest's queue and what the host holds
// back for it (a blocked signal stays pending in the host thread, as its mask is the guest's).
uint32_t guest_sigpending(ThreadHost* th) {
  // Linux includes process-wide pending signals in every blocked thread's
  // view. After disable, this thread can only report its own queued signals.
  if (th && th->no_signals) return __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE);
  sigset_t host{};
  sigemptyset(&host);
  ::sigpending(&host);
  uint32_t pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
  if (th) pend |= __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0 && sigismember(&host, lsig) == 1) pend |= 1u << (dsig - 1);
  }
  return pend;
}

// pselect's wait: poll with the guest's mask replaced by dmask for the wait, as
// guest_sigsuspend has it. A signal dmask lets through (pending before the wait or arriving
// during it) ends the wait with EINTR and runs under dmask, after which the thread's own mask
// is back (as XNU's pselect). Returns poll's count, or -1 with *err set.
int guest_pselect_wait(ThreadHost* th, uint32_t dmask, struct pollfd* fds, nfds_t nfds, int timeout_ms, int* err) {
  dmask = delivery_mask(th, dmask & ~kUncatchableDarwinMask);
  const uint32_t old_dmask = th ? th->guest_sigmask : read_host_sigmask_darwin();
  sigset_t all_deliv{}, saved_lmask{}, lmask{};
  sigemptyset(&all_deliv);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&all_deliv, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &all_deliv, &saved_lmask);
  lmask = saved_lmask;
  apply_darwin_mask_to_sigset(dmask, &lmask);
  timespec deadline{};
  if (timeout_ms >= 0) {
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += static_cast<long>(timeout_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec += 1; deadline.tv_nsec -= 1000000000; }
  }
  for (;;) {
    if (__atomic_exchange_n(&g_need_reap_children, 0, __ATOMIC_ACQ_REL) ||
        (g_sigchld_autoreap.load(std::memory_order_acquire) &&
         !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
      proc::reap_auto_reaped_children();
    }
    uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
    uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
    if (((th_pend | gl_pend) & ~dmask) != 0) {
      if (th && dmask != old_dmask) {
        th->sigsuspend_restore_mask = old_dmask;
        th->sigsuspend_temp_mask = dmask;
        th->has_sigsuspend_restore = 1;
      }
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      *err = d::EINTR_;
      return -1;
    }
    timespec left{}, *wait = nullptr;
    if (timeout_ms >= 0) {
      timespec now{};
      clock_gettime(CLOCK_MONOTONIC, &now);
      left.tv_sec = deadline.tv_sec - now.tv_sec;
      left.tv_nsec = deadline.tv_nsec - now.tv_nsec;
      if (left.tv_nsec < 0) { left.tv_sec -= 1; left.tv_nsec += 1000000000; }
      if (left.tv_sec < 0) left = timespec{};
      wait = &left;
    }
    int r = ::ppoll(fds, nfds, wait, &lmask);
    if (r >= 0 || errno != EINTR || exec_stop_requested()) {
      int e = errno;
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      if (r < 0) *err = d::err(e);
      return r;
    }
  }
}

int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr) {
  if (oss_addr && !vm::range_in_guest(oss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (nss_addr && !vm::range_in_guest(nss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (oss_addr) {
    DarwinSigAltStack oss{};
    if (th) {
      oss.ss_sp = th->altstack_sp;
      oss.ss_size = th->altstack_size;
      oss.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
    } else {
      oss.ss_flags = kDarwinSsDisable;
    }
    memcpy(reinterpret_cast<void*>(oss_addr), &oss, sizeof oss);
  }
  if (nss_addr && th) {
    if (th->on_altstack) return d::EPERM_;
    DarwinSigAltStack nss{};
    memcpy(&nss, reinterpret_cast<const void*>(nss_addr), sizeof nss);
    if (nss.ss_flags & ~kDarwinSsDisable) return d::EINVAL_;
    if (nss.ss_flags & kDarwinSsDisable) {
      th->altstack_sp = 0;
      th->altstack_size = 0;
      th->altstack_flags = kDarwinSsDisable;
    } else {
      if (nss.ss_size < 32768) return d::ENOMEM_;
      th->altstack_sp = nss.ss_sp;
      th->altstack_size = nss.ss_size;
      th->altstack_flags = 0;
    }
  }
  return 0;
}

bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle, int* err_out) {
  *err_out = 0;
  if (uctx_addr == 0) {
    uint32_t style = static_cast<uint32_t>(infostyle);
    if (th) {
      if (style == kUcSetAltStack) th->on_altstack = 1;
      else if (style == kUcResetAltStack) th->on_altstack = 0;
    }
    return false;
  }
  if (!vm::range_in_guest(uctx_addr, sizeof(DarwinUContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinUContext64 duc{};
  memcpy(&duc, reinterpret_cast<const void*>(uctx_addr), sizeof duc);
  if (!vm::range_in_guest(duc.uc_mcontext, sizeof(DarwinMContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinMContext64 dmc{};
  memcpy(&dmc, reinterpret_cast<const void*>(duc.uc_mcontext), sizeof dmc);
  if (!vm::in_guest(dmc.ss.pc)) {
    *err_out = d::EINVAL_;
    return false;
  }

  auto& m = uc->uc_mcontext;
  for (int i = 0; i < 29; ++i) m.regs[i] = dmc.ss.x[i];
  if (th && th->tsd) m.regs[18] = th->tsd;
  m.regs[29] = dmc.ss.fp;
  m.regs[30] = dmc.ss.lr;
  m.sp = dmc.ss.sp;
  m.pc = dmc.ss.pc;
  m.pstate = (m.pstate & ~0xf0000000ull) | (static_cast<uint64_t>(dmc.ss.cpsr) & 0xf0000000ull);

  if (th && uc == &th->fast_uc) {
    memcpy(th->fast_q, dmc.ns.v, sizeof dmc.ns.v);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(fp->vregs, dmc.ns.v, sizeof dmc.ns.v);
    fp->fpsr = dmc.ns.fpsr;
    fp->fpcr = dmc.ns.fpcr;
  }

  uint32_t restored_mask = duc.uc_sigmask & ~kUncatchableDarwinMask;
  if (th) {
    th->on_altstack = (duc.uc_onstack != 0) ? 1 : 0;
    th->guest_sigmask = restored_mask;
  }
  sync_host_sigmask(restored_mask);
  return true;
}

bool guest_signal_is_caught(int dsig) {
  if (dsig < 1 || dsig > 31 || !is_deliverable_darwin_sig(dsig)) return false;
  SigActHold h;
  return g_guest_actions[dsig].handler > 1 && g_guest_actions[dsig].tramp != 0;
}

// Ignored, but watched by a signal knote: a post must still reach the process, to be counted.
bool guest_signal_is_counted(int dsig) {
  if (dsig < 1 || dsig > 31 || !(g_sig_watched.load() & (1u << (dsig - 1)))) return false;
  SigActHold h;
  return g_guest_actions[dsig].handler == 1;
}

bool guest_signal_has_pending(ThreadHost* th) {
  uint32_t mask = delivery_mask(th, th ? th->guest_sigmask : 0);
  uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
  uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
  return ((th_pend | gl_pend) & ~mask) != 0;
}

bool guest_sigchld_autoreap() {
  return g_sigchld_autoreap.load(std::memory_order_acquire);
}

void guest_signals_set_mask(ThreadHost* th, uint32_t dmask) {
  dmask &= ~kUncatchableDarwinMask;
  if (th) th->guest_sigmask = dmask;
  sync_host_sigmask(dmask);
}

void guest_signals_reset_default(uint32_t dmask) {
  SigActHold h;
  for (int dsig : kDeliverableDarwinSigs) {
    if (!(dmask & (1u << (dsig - 1)))) continue;
    g_guest_actions[dsig] = {};
    if (dsig == 20) {
      g_sigchld_autoreap.store(false, std::memory_order_release);
      g_sigchld_caught.store(false, std::memory_order_release);
    }
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) signal(lsig, SIG_DFL);
  }
}

void guest_signals_on_fork(ThreadHost* th) {
  g_sigact_lock.store(0, std::memory_order_relaxed);
  __atomic_store_n(&g_pending_guest_sigs, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_need_reap_children, 0, __ATOMIC_RELAXED);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    th->pending_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->thread_port_key = 0;
  }
}

void guest_signals_on_exec(ThreadHost* th) {
  {
    SigActHold h;
    for (int dsig = 1; dsig <= 31; ++dsig) {
      if (g_guest_actions[dsig].handler > 1) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        if (is_deliverable_darwin_sig(dsig)) {
          int lsig = proc::darwin_signal_to_linux(dsig);
          if (lsig > 0) signal(lsig, SIG_DFL);
        }
      }
    }
  }
  __atomic_store_n(&g_pending_guest_sigs, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_need_reap_children, 0, __ATOMIC_RELAXED);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    // Fork inherits no rights to the parent's thread handlers. Exec keeps
    // the task and must release the calling thread's own old rights.
    for (auto& x : th->exc) {
      ipc::right_drop(x.port);
      x = {};
    }
    th->exc_wait = 0;
    th->pending_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->on_altstack = 0;
    th->altstack_sp = 0;
    th->altstack_size = 0;
    th->altstack_flags = kDarwinSsDisable;
    th->thread_port_key = 0;
  }
}

void install_seccomp() {
  // Trap every syscall whose pc is in [kGuestLo, kGuestHi): the guest's code.
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestLo >> 32), 0, 2),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::guest_hi() >> 32), 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fatal("no_new_privs");
  // TSYNC: every thread of the process gets the filter.
  if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0)
    fatal("seccomp: %s", strerror(errno));
}

}  // namespace idroid
