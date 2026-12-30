// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <atomic>
#include <cstdint>
#include <poll.h>
#include <pthread.h>
#include <ucontext.h>

namespace idroid {

// At the base of every guest thread's 256 KiB-aligned alternate signal stack.
// [base, base + kAltStackOffset) sits below sigaltstack so signals can never overwrite
// the fast-svc scratch/context area even during the stack switch back to guest code.
struct ThreadHost {
  static constexpr uint64_t kMagic = 0x524f4944;  // "DIOR"
  static constexpr uint64_t kStackSize = 0x40000;
  static constexpr uint64_t kAltStackOffset = 0x2000;
  uint64_t magic;       // +0
  uint64_t host_x18;    // +8
  uint64_t tsd;         // +16: guest thread pointer (TPIDRRO_EL0 as the guest sees it)
  uint32_t thread_port; // +24
  uint32_t reply_port;  // +28
  uint64_t guest_tid;   // +32
  int32_t host_tid;     // +40
  int32_t in_handler;   // +44
  uint64_t host_tpidr;  // +48: bionic's TLS (entry.S)
  ucontext_t* in_call;  // +56: the guest's registers while the thread is in a system call, else null
  uint64_t tmp_x15;     // +64: fast-svc scratch for guest x15 (entry.S / trampoline)
  uint64_t tmp_x16;     // +72: fast-svc scratch for guest x16 (entry.S / trampoline)
  uint32_t pending_sigs;   // +80: per-thread pending Darwin signals (checked in entry.S)
  uint32_t guest_sigmask;  // +84: per-thread blocked Darwin signals (checked in entry.S)
  int32_t suspend_count;   // +88: Mach thread_suspend outstanding count (checked in entry.S)
  uint32_t traps;          // +92: how many it has made (trap.cpp: when to look at the quiescent counter)
  alignas(16) uint64_t fast_q[64];  // +96: saved guest q0..q31 (512 bytes)
  alignas(16) ucontext_t fast_uc;   // +608: guest register frame for userspace fast svc
  // Mach thread_suspend completion state from another thread of the process: whether the
  // thread stands still for suspends, with the guest registers it stands with. Futex words.
  int32_t stopped;
  ucontext_t* stopped_uc;
  int32_t call_state;  // 1 in a system call, 2 once a suspender took the call's registers
  // Per-thread guest POSIX signal state (Darwin 32-bit signal masks, bit dsig-1).
  uint32_t sigsuspend_restore_mask;
  uint32_t sigsuspend_temp_mask;
  uint8_t has_sigsuspend_restore;
  uint8_t on_altstack;
  uint8_t _sig_pad[2];
  uint64_t altstack_sp;
  uint64_t altstack_size;
  int32_t altstack_flags;
  uint8_t can_restart;
  uint8_t _altstack_pad[3];
  uint64_t restart_pc;
  uint64_t restart_x0;
  uint64_t restart_x16;
  uint64_t restart_pstate;
  // Stable IPC key of this thread's kThread port, as task_threads last saw it (live_threads):
  // it finds the thread again under another name for that port.
  uint64_t thread_port_key;
  // The thread waits for the answer to its exception message: its registers (in_call) are
  // its state, readable and settable as a suspended thread's are.
  int32_t exc_wait;
  // thread_set_exception_ports: per exception type, the port (its id, a send right), the
  // behavior and the flavor. Asked before the task's.
  struct { uint32_t port, behavior, flavor; } exc[14];
  // pthread_setname_np's name (proc_info PROC_SELFSET_THREADNAME), for thread_info.
  char name[64];
  // __disable_threadsignal (pthread_exit): no signal is delivered to this thread any more,
  // whatever the mask it reports.
  uint8_t no_signals;
  int32_t exec_stop;  // a peer is replacing this process's image
};
static_assert(__builtin_offsetof(ThreadHost, host_x18) == 8);
static_assert(__builtin_offsetof(ThreadHost, tsd) == 16);  // fwprep TLS islands
static_assert(__builtin_offsetof(ThreadHost, host_tid) == 40);
static_assert(__builtin_offsetof(ThreadHost, host_tpidr) == 48);
static_assert(__builtin_offsetof(ThreadHost, tmp_x15) == 64);
static_assert(__builtin_offsetof(ThreadHost, tmp_x16) == 72);
static_assert(__builtin_offsetof(ThreadHost, pending_sigs) == 80);
static_assert(__builtin_offsetof(ThreadHost, guest_sigmask) == 84);
static_assert(__builtin_offsetof(ThreadHost, suspend_count) == 88);
static_assert(__builtin_offsetof(ThreadHost, fast_q) == 96);
static_assert(__builtin_offsetof(ThreadHost, fast_uc) == 608);
static_assert(__builtin_offsetof(ucontext_t, uc_mcontext) == 176);
static_assert(__builtin_offsetof(mcontext_t, regs) == 8);
static_assert(__builtin_offsetof(mcontext_t, sp) == 256);
static_assert(__builtin_offsetof(mcontext_t, pc) == 264);
static_assert(__builtin_offsetof(mcontext_t, pstate) == 272);
static_assert(sizeof(ThreadHost) <= ThreadHost::kAltStackOffset);

// Sets up the calling host thread to run guest code: alternate stack with its
// ThreadHost, pointer-authentication keys off. Returns the block.
ThreadHost* thread_prepare();
// Whether thread_suspend_port / thread_resume_port can find this thread (the table holds 1024).
bool thread_registered(const ThreadHost* th);
// One live thread as task_threads sees it: copies, so that nothing points into a thread's block
// once the list is returned.
struct LiveThread {
  uint32_t port;  // the name the thread knows its port by
  uint64_t key;   // the stable IPC key of that port
};
// The threads of this process that can run guest code and have a port, at most `max`, for Mach
// task_threads. The caller makes the send rights from the keys; a thread that ended since is
// then simply not found by thread_info and the like.
uint32_t live_threads(LiveThread* out, uint32_t max);
// Where that table of threads is, for a debugger (kernel/debuginfo.h).
uint64_t live_threads_table();
// The name ikernel's own host threads go by (create_host_thread), which thread_list leaves out.
inline constexpr char kHostThreadName[] = "ikernel";
// proc_info's threads of a process (PROC_PIDLISTTHREADS, PROC_PIDLISTTHREADIDS): host_pid 0 for
// this one, whose threads' handles are their thread pointers; another's handle is its id. Up to
// `max` in `out`; returns how many there are.
uint32_t thread_list(int host_pid, uint64_t* out, uint32_t max, bool ids);
// One of them's struct proc_threadinfo (112 bytes) by handle or id; `program` is the process's
// program name, which its main thread's host name carries. False if there is none.
bool thread_list_info(int host_pid, const char* program, uint64_t key, bool by_id, uint8_t* out);
// The calling thread is about to end (pthread_exit follows): its block may be reused once
// it is gone.
void thread_retire();
// Re-enter blocking waits only while this thread still belongs to the current image.
bool exec_stop_requested();
bool stop_exec_peers();
void threads_retired_reset();  // in a forked child
ThreadHost* current_thread();  // valid inside the signal handler

// kill -PWR PID from outside: every thread of the process logs where its guest code is
// (the program counter and the frames' return addresses; in a system call, the call's).
// For a system that has stopped doing something: what each thread waits in.
inline constexpr int kDumpSignal = 30;  // SIGPWR, which no guest signal maps to

// Mach thread_suspend, thread_resume and thread_get_state on a thread of this process named
// by its thread port (in this process's space), as a garbage collector stops the world with
// them (Boehm GC's darwin_stop_world, in Unity's IL2CPP). KERN_* results. A thread suspended
// in guest code stands still in kSuspendSignal's handler; one in a system call stands with the
// call's guest registers and stops where the call returns to guest code, so it never stops
// inside the kernel holding a lock.
inline constexpr int kSuspendSignal = 63;  // a real-time signal no guest signal maps to
int thread_suspend_port(uint32_t port);
int thread_resume_port(uint32_t port);
// ARM_THREAD_STATE64 (flavor 6, 68 words) or ARM_THREAD_STATE (1, unified: 70 words) into
// `out` (room for `*count` words); `*count` becomes the words written.
int thread_get_state_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count);
// Mach thread_info of a thread of this process named by its thread port: THREAD_BASIC_INFO,
// THREAD_IDENTIFIER_INFO and THREAD_EXTENDED_INFO, as XNU fills them, into `out` (room for
// `*count` words); `*count` becomes the words written. KERN_* results.
int thread_info_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count);
// __disable_threadsignal: the calling thread takes no signal from now on (it is ending); one
// sent to the process goes to another thread. The mask it reports does not change.
void guest_disable_threadsignal(ThreadHost* th);
void guest_post_sigpipe();
int guest_signal_self(ThreadHost* th, int dsig, ucontext_t* uc);
// The calling thread's name (pthread_setname_np), at most 63 bytes kept.
void thread_set_name(const char* name, size_t len);
int thread_set_state_port(uint32_t port, uint32_t flavor, const uint32_t* in, uint32_t count);
// A thread's own exception handlers, as ipc::exception_set and exception_get are the task's.
int thread_exception_set(uint32_t port, uint32_t mask, uint32_t name, uint32_t behavior, uint32_t flavor);
int thread_exception_get(uint32_t port, int type, uint32_t* name, uint32_t* behavior, uint32_t* flavor,
                         uint32_t* port_id);
// Where another thread of the process stands in guest code, for a crash report.
struct ReportThread {
  uint64_t id, pc, lr, fp, sp;
};
// Only for a process that is about to end: stops its other threads for good (as
// thread_suspend_port does, waiting no longer than budget_ms in all) and gives the guest
// registers of those that stopped, at most `max`. Returns how many; *self_id is the calling
// thread's id, as the others' are given.
uint32_t stop_threads_for_report(ReportThread* out, uint32_t max, int budget_ms, uint64_t* self_id);
// Where a system call returns to guest code: stops there while the thread is suspended.
void stop_if_suspended(ThreadHost* th, ucontext_t* uc);

// Guest POSIX signal disposition, mask, sigsuspend, sigaltstack, and sigreturn.
int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr);
int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr);
int guest_sigsuspend(ThreadHost* th, uint32_t dmask);
// __sigwait(set, sig): takes a pending signal of the set at `set_addr`, sleeping until one
// comes, and writes its number to `sig_addr` (kernel/sigwait.h).
int guest_sigwait(ThreadHost* th, uint64_t set_addr, uint64_t sig_addr);
uint32_t guest_sigpending(ThreadHost* th);
int guest_pselect_wait(ThreadHost* th, uint32_t dmask, struct pollfd* fds, nfds_t nfds, int timeout_ms, int* err);
int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr);
bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle, int* err_out);
bool guest_signal_is_caught(int dsig);
// Whether the guest left the signal at its default action (neither caught nor ignored).
bool guest_signal_is_default(int dsig);
bool guest_signal_is_counted(int dsig);  // ignored, but a signal knote watches it
bool guest_signal_has_pending(ThreadHost* th);
bool guest_sigchld_autoreap();
void guest_signals_set_mask(ThreadHost* th, uint32_t dmask);
void guest_signals_reset_default(uint32_t dmask);
void guest_signals_on_fork(ThreadHost* th);
void guest_signals_on_exec(ThreadHost* th);

// EVFILT_SIGNAL (kevent.cpp). XNU counts every signal posted to a process for its signal
// knotes, whatever the signal's disposition: libdispatch's signal sources set the signal to
// SIG_IGN and watch it with kevent (SpringBoard and runningboardd learn of launchd's SIGTERM
// at shutdown that way). Watched: an ignored signal still reaches ikernel, and is counted.
void watch_guest_signal(int dsig);
uint32_t guest_signal_posts(int dsig);
std::atomic<uint32_t>* guest_signal_posts_word();  // bumped (and futex-woken) at each post

// pthread_create for every thread of the kernel's: it starts with kDumpSignal blocked (a
// thread that will run guest code takes it in thread_prepare).
// `own`: one of ikernel's own threads, named kHostThreadName; a guest thread's is false.
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg,
                       bool own = true);

// Installs the signal handlers (process-wide) and the seccomp filter that traps every
// `svc` issued from the guest range (inherited by new threads and forks).
void install_signal_handlers();
// --probe ADDR[:HITS[:REG:OFF[:OFF2]]] (hex address and offsets): log the registers when guest code reaches ADDR (in the programs
// --only names, or all). probes_arm() plants them once the image is mapped.
// Logs the return addresses of the guest frames from the frame record at fp outwards.
void log_guest_frames(uint64_t fp);
// Logs the reasons the process's libraries left for the crash reporter (their __crash_info).
void log_crash_messages();
void probe_add(uint64_t addr, int hits, int reg = -1, int64_t off = 0, int64_t off2 = INT64_MIN);
void probes_arm();
void poke_add(uint64_t addr, uint32_t insn);
void probes_enable(bool on);
bool probes_configured();
extern uint32_t g_probe_after;
void probe_tick();  // every trap: arms the probes at the program's 2000th
void install_seccomp();

}  // namespace idroid

// regs: x0..x7, sp, pc, x18
extern "C" void idroid_enter_guest_regs(const uint64_t* regs) __attribute__((noreturn));
// Userspace fast-svc entry jumped to from rewritten svc #0x80 trampolines (entry.S).
extern "C" void idroid_fast_svc_entry();
// Store one word at a checked guest address, returning -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_store32(void* addr, uint32_t value);
// Whether a byte of the guest's can be read, or written: 0, or -1 where that faults.
extern "C" int idroid_guest_can_read(const void* p);
extern "C" int idroid_guest_can_write(const void* p);
// Fault-contained 32-bit atomic compare-exchange on aligned guest memory (entry.S).
// Returns 1 on swap, 0 on mismatch (*expected updated), -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t desired);
extern "C" char idroid_guest_word_fault_lo[];
extern "C" char idroid_guest_word_fault_hi[];
extern "C" char idroid_guest_word_recover[];
