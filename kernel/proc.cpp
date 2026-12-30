// SPDX-License-Identifier: GPL-3.0-or-later

#include "debuginfo.h"
#include "proc.h"

#include "acl.h"
#include "battery.h"
#include "fileport.h"
#include "gpu.h"
#include "hostlink.h"
#include "identity.h"
#include "iokit.h"
#include "iosurface.h"
#include "mapeof.h"
#include "torch.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

#include "commpage.h"
#include "crashreport.h"
#include "darwin.h"
#include "ipc.h"
#include "kevent.h"
#include "loader.h"
#include "log.h"
#include "bundle_id.h"
#include "path.h"
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "vm.h"
#include "wifi.h"

namespace idroid {
// (Initialized, so that it is in the data ikernel's file maps, where the debugger looks.)
DebugInfo g_debug_info = {DebugInfo::kMagic1, DebugInfo::kMagic2, 0, 0, 0, 0, 0, 0, 0, "ios"};
extern char g_exe_path[1024];
}

// Read by entry.S, which answers getpid, getppid and the credential calls without a trap frame:
// this process's Proc, and whether a thread of it has ever taken on another identity (settid;
// those calls then go the slow way until the next fork or spawn).
extern "C" {
__attribute__((visibility("hidden"))) const void* g_fast_proc = nullptr;
__attribute__((visibility("hidden"))) uint8_t g_fast_cred_assumed = 0;
}

namespace idroid::proc {
const char* g_guest_env[16];
int g_nguest_env = 0;
bool g_sileo_enabled = false;
bool g_develop = false;
bool g_tweaks_enabled = false;
bool g_roothide = false;
char g_jb[256] = "/var/jb";
const char* g_panel_env = nullptr;
namespace {

namespace d = idroid::darwin;

pid_t fork_guest() {
  battery::before_fork();
  hostlink::battery_before_fork();
  hostlink::volume_before_fork();
  torch::before_fork();
  hostlink::torch_before_fork();
  wifi::before_fork();
  fileport::before_fork();
  trap::necp_before_fork();
  trap::codesign_before_fork();
  iosurface::before_fork();
  vm::before_fork();
  pid_t child = ::fork();
  const int saved_errno = errno;
  vm::after_fork();
  iosurface::after_fork();
  trap::codesign_after_fork(child == 0);
  if (child == 0) {
    shm::forked();
    path::fork_child();
    trap::reset_aio(true);
  }
  trap::necp_after_fork();
  fileport::after_fork(child == 0);
  wifi::after_fork(child == 0);
  hostlink::torch_after_fork(child == 0);
  torch::after_fork(child == 0);
  hostlink::volume_after_fork(child == 0);
  hostlink::battery_after_fork(child == 0);
  battery::after_fork(child == 0);
  errno = saved_errno;
  return child;
}

struct Proc {
  bool used;
  bool exited;
  int32_t pid;
  int32_t ppid;
  int32_t pgid;
  int32_t sid;
  int32_t host_pid;
  int32_t host_pgid;
  int32_t task;
  int32_t status;
  int32_t suspend_count;          // > 0: held before entering guest code
  int32_t pid_suspended;          // pid_suspend's, a hold of its own: pid_resume ends that alone
  std::atomic<uint32_t> suspend_seq;
  uint32_t execs;                 // EVFILT_PROC: images entered (NOTE_EXEC)
  uint32_t forks;                 // children created (NOTE_FORK)
  char path[512];
  ExecImage image;                // the file the executable was mapped from (see proc.h)
  char comm[17];                  // the executable's name (p_comm, MAXCOMLEN), from its full path
  Cred cred;                      // inherited by spawned children
  uint32_t persona;               // kNoPersona, or the persona it was spawned into (inherited)
  int32_t asid;                   // audit session id (default 100000, inherited)
  bool task_gone;                 // its task (port space) has been destroyed
  bool adopted;                   // no guest parent left to collect its exit status
  bool sandboxed;                 // a sandbox profile was applied to it (inherited); see set_sandboxed
  bool tweak_injected;            // managed opt-in injector applied by ikernel
  uint32_t child_exited;          // nonzero when a child exited (for lock-free SIGCHLD autoreap)
  char container[512];            // sandbox data container path, if containerized
  char pending_container[512];    // issued to this pid, not inherited on fork or spawn
  uint64_t start_abstime;         // mach_absolute_time when this process started
  uint64_t tcp_rx_bytes, tcp_tx_bytes, tcp_rx_packets, tcp_tx_packets;
  uint64_t udp_rx_bytes, udp_tx_bytes, udp_rx_packets, udp_tx_packets;
  bool jetsam_set;                // runningboardd gave it a jetsam priority (band)
  int32_t jetsam_priority;
  bool sugid;                     // P_SUGID: its image changed its ids (setuid/setgid); issetugid
  uint64_t dyld_info_addr;        // where dyld keeps its dyld_all_image_infos (TASK_DYLD_INFO)
  uint32_t dyld_info_size;
};

struct Table {
  Transfers transfers;
  shm::Lock lock;
  std::atomic<uint32_t> events;  // bumped on every exec, fork and exit (EVFILT_PROC)
  void* slots[8];                // shared kernel objects other modules keep (by name below)
  int32_t next_pid;
  std::atomic<int32_t> mem_level;  // host memory pressure for every guest process (in the arena,
                                   // so forks and other processes read pid 1's live value)
  std::atomic<uint32_t> sb_tweak_crashes;  // consecutive startup crashes of tweak-injected SpringBoard
  std::atomic<int64_t> sb_last_exec_ns;    // steady_clock ns of last SpringBoard exec
  bool sb_culprit_exact;                   // true if sb_culprit came directly from a crash backtrace
  char sb_culprit[256];                    // culprit tweak .dylib name(s) recorded before safe mode
  char boot_session_uuid[40];              // per-boot kern.bootsessionuuid (uppercase UUID)
  std::atomic<int32_t> will_shutdown;      // kern.willshutdown, which launchd sets as it shuts down
  // wait4 or orphan adoption can release the slot before a registered
  // EVFILT_PROC observer runs. Keep that final state keyed by guest PID.
  struct {
    int32_t pid, status;
    uint32_t execs, forks;
  } exits[kMaxProcs];
  Proc procs[kMaxProcs];  // a slot stays taken until the process is reaped
};

Table* g;
int g_self = 0;  // slot (== task) of this process

Proc& self() { return g->procs[g_self]; }

// entry.S's PROC_* and CRED_* offsets.
static_assert(offsetof(Proc, pid) == 4 && offsetof(Proc, ppid) == 8 && offsetof(Proc, cred) == 628);
static_assert(offsetof(Cred, ruid) == 0 && offsetof(Cred, euid) == 4 && offsetof(Cred, rgid) == 12 &&
              offsetof(Cred, egid) == 16);

// This process is the one in a slot from now on (its first program, a spawn's or a fork's child).
void become(int slot) {
  g_self = slot;
  g_debug_info.pid = g->procs[slot].pid;
  g_fast_proc = &g->procs[slot];
  g_fast_cred_assumed = 0;
}

// This process's host descriptor on its executable (ExecImage::fd), at a high number the
// guest does not use (as fileports keep theirs). A fork's child inherits it with the image.
int g_image_fd = -1;

// At exec: holds the executable at guest path `gpath` open and records which file it is,
// for csops to read its signature from that file for as long as the process runs.
void hold_image(const char* gpath) {
  ExecImage img = {};
  img.host_pid = getpid();
  img.fd = -1;
  char hp[path::kMax];
  int fd = path::resolve(gpath, true, hp) == 0 ? open(hp, O_RDONLY | O_CLOEXEC) : -1;
  struct stat st;
  if (fd >= 0 && fstat(fd, &st) == 0) {
    img.dev = st.st_dev;
    img.ino = st.st_ino;
    img.size = static_cast<uint64_t>(st.st_size);
    img.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    img.fd = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  }
  if (fd >= 0) close(fd);
  if (g_image_fd >= 0) close(g_image_fd);
  g_image_fd = img.fd;
  shm::Hold h(g->lock);
  self().image = img;
}

// Linux reparents orphans to the nearest subreaper. Mirror that handoff
// under the process lock before their old parent's slot can be reused.
void mark_exited(Proc& p) {
  if (p.exited) return;
  p.exited = true;
  g->exits[p.pid % kMaxProcs] = {p.pid, p.status, p.execs, p.forks};
  if (p.pid == 1 || !p.forks || g->procs[0].pid != 1) return;
  for (auto& child : g->procs) {
    if (!child.used || child.ppid != p.pid) continue;
    child.ppid = 1;
    child.adopted = true;
  }
}

// Under the process lock, claim the task once. The IPC slot and the process
// table entry have independent lifetimes. Destroy the task after unlocking.
int take_task(Proc& p) {
  if (p.task_gone) return -1;
  p.task_gone = true;
  return p.task;
}

// A failed fork (host == 0), or a child reaped after a failed spawn. A watcher
// or a concurrent wait4 may already have retired the task or the process.
void discard_child(int pslot, int slot, int32_t pid, pid_t host) {
  int task;
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    if (!p.used || p.pid != pid || p.host_pid != host || p.task != slot) return;
    mark_exited(p);
    p.used = false;
    task = take_task(p);
  }
  if (task >= 0) ipc::task_destroy(task, pid);
}

// p_comm as XNU sets it at exec: the last component of the full path, before `path` may
// cut it off.
void set_comm(Proc& p, const char* full_path) {
  const char* base = strrchr(full_path, '/');
  snprintf(p.comm, sizeof p.comm, "%s", base ? base + 1 : full_path);
}

// An exec of a running process (not a spawned child's first image): NOTE_EXEC.
void note_exec() {
  {
    shm::Hold h(g->lock);
    self().execs++;
  }
  shm::wake_all(&g->events);
}

Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs)
    if (p.used && p.pid == pid) return &p;
  return nullptr;
}

// posix_spawn's persona attributes (_posix_spawn_persona_info: id, flags, uid, gid): the
// process enters the persona, with the ids the flags name (POSIX_SPAWN_PERSONA_UID/GID).
void adopt_persona(Proc& p, const uint32_t* info) {
  p.persona = info[0];
  if (info[1] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[2];
  if (info[1] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[3];
}

// posix_spawn's POSIX credentials (_posix_spawn_posix_cred_info: flags, uid, gid, then the
// groups; posix_spawnattr_set_uid_np and set_gid_np fill it): the process starts with the ids
// the flags name (POSIX_SPAWN_POSIX_CRED_UID/GID), real, effective and saved alike. The
// supplementary groups are not kept, as setgroups' are not.
void adopt_posix_cred(Proc& p, const uint32_t* info) {
  if (info[0] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[1];
  if (info[0] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[2];
}

Proc* by_host_pid(int32_t hp) {
  for (auto& p : g->procs)
    if (p.used && p.host_pid == hp) return &p;
  return nullptr;
}

// Copies a NULL-terminated guest string array into the host heap.
// True when --only names this program (or is not given).
bool only_matches(const char* gpath) {
  if (!g_log_only[0]) return true;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) return true;
    p += len + (e ? 1 : 0);
  }
  return false;
}

// The strings added to a program's environment, into `out` (room for 20): the --guest-env
// ones, or none of them when --only names other programs (some daemons do not survive a
// changed environment), and the panel's, which every program gets. Returns how many.
int guest_env(const char* gpath, const char** out) {
  int n = 0;
  if (only_matches(gpath))
    for (int i = 0; i < g_nguest_env; ++i) {
      // A later --guest-env of the same name replaces this one (ikernel.args, which follows
      // the app's options, overrides them): a guest's getenv finds the first of a name.
      const char* eq = strchr(g_guest_env[i], '=');
      size_t len = eq ? static_cast<size_t>(eq - g_guest_env[i]) + 1 : strlen(g_guest_env[i]) + 1;
      bool replaced = false;
      for (int j = i + 1; j < g_nguest_env && !replaced; ++j)
        replaced = strncmp(g_guest_env[i], g_guest_env[j], len) == 0;
      if (!replaced) out[n++] = g_guest_env[i];
    }
  if (g_panel_env) out[n++] = g_panel_env;
  // An app the user installed, on a device made for development: its output is kept in a file
  // (below), and these have it written there as it comes, as Xcode has it: stdout unbuffered
  // (Foundation), and os_log's lines, which are Swift's Logger's too, on stderr as well.
  if (g_develop && strstr(gpath, "/var/containers/Bundle/Application/")) {
    out[n++] = "NSUnbufferedIO=YES";
    out[n++] = "OS_ACTIVITY_DT_MODE=1";
    out[n++] = "OS_ACTIVITY_MODE=debug";
  }
  return n;
}

// `extra`: strings appended to the copy (--guest-env, for every program's environment).
char** copy_strings(uint64_t arr, const char* const* extra = nullptr, int nextra = 0) {
  const uint64_t* v = reinterpret_cast<const uint64_t*>(arr);
  size_t n = 0;
  while (v && v[n]) ++n;
  char** r = static_cast<char**>(calloc(n + nextra + 1, sizeof(char*)));
  for (size_t i = 0; i < n; ++i) r[i] = strdup(reinterpret_cast<const char*>(v[i]));
  for (int i = 0; i < nextra; ++i) r[n + i] = strdup(extra[i]);
  return r;
}

const int kSigMap[][2] = {  // Darwin, Linux (those that differ)
    {7, 0} /*SIGEMT*/, {10, SIGBUS}, {12, SIGSYS}, {16, SIGURG}, {17, SIGSTOP}, {18, SIGTSTP},
    {19, SIGCONT}, {20, SIGCHLD}, {23, SIGIO}, {29, 0} /*SIGINFO*/, {30, SIGUSR1}, {31, SIGUSR2},
    {21, SIGTTIN}, {22, SIGTTOU}, {24, SIGXCPU}, {25, SIGXFSZ}, {26, SIGVTALRM}, {27, SIGPROF},
    {28, SIGWINCH}};

int wait_status_to_darwin(int st) {
  if (WIFSIGNALED(st)) return (st & ~0x7f) | (linux_signal_to_darwin(WTERMSIG(st)) & 0x7f);
  if (WIFSTOPPED(st)) return (linux_signal_to_darwin(WSTOPSIG(st)) << 8) | 0x7f;
  return st;
}

}  // namespace

int darwin_signal_to_linux(int sig) {
  for (auto& m : kSigMap)
    if (m[0] == sig) return m[1];
  return sig;
}

int linux_signal_to_darwin(int sig) {
  for (auto& m : kSigMap)
    if (m[1] == sig && m[1]) return m[0];
  return sig;
}

namespace {
const char* const kSlotNames[8] = {"personas", "audit"};
}

void* shared_slot(const char* name, size_t size) {
  for (int i = 0; i < 8; ++i)
    if (kSlotNames[i] && strcmp(kSlotNames[i], name) == 0) {
      // Made by the first process (before any fork), so every process has the same pointer.
      if (!g->slots[i]) g->slots[i] = shm::alloc(size);
      return g->slots[i];
    }
  return nullptr;
}

void init_first(int32_t pid) {
  // Otherwise the outer init reaps orphaned guests without telling ikernel,
  // leaving their Mach receive rights alive after a fatal signal.
  if (pid == 1 && prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) < 0)
    fatal("cannot adopt orphaned processes: errno %d", errno);
  g = shm::make<Table>();
  g->next_pid = pid + 1;
  g->mem_level = 80;  // until the first pressure look, as this level always answered
  static constexpr const char kFallbackBootUUID[] = "6F1B2B7C-34A4-4E0C-9B0A-1D4D8E2A9C10";
  memcpy(g->boot_session_uuid, kFallbackBootUUID, sizeof kFallbackBootUUID);
  if (int ufd = open("/proc/sys/kernel/random/uuid", O_RDONLY | O_CLOEXEC); ufd >= 0) {
    char ubuf[40] = {};
    ssize_t n = read(ufd, ubuf, sizeof(ubuf) - 1);
    close(ufd);
    if (n >= 36) {
      for (int i = 0; i < 36; ++i) {
        char c = ubuf[i];
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
        g->boot_session_uuid[i] = c;
      }
      g->boot_session_uuid[36] = '\0';
    }
  }
  shared_slot("personas", 32 * 1024);
  shared_slot("audit", 16 * 1024);
  Proc& p = g->procs[0];
  p.used = true;
  p.pid = pid;
  p.ppid = 0;
  p.pgid = pid;
  p.sid = pid;
  p.host_pid = getpid();
  p.host_pgid = static_cast<int32_t>(getpgrp());
  p.task = 0;
  p.persona = kNoPersona;
  p.asid = 100000;
  p.start_abstime = commpage::absolute_time();
  become(0);
}

int32_t self_pid() { return self().pid; }
const char* boot_session_uuid() {
  return (g && g->boot_session_uuid[0]) ? g->boot_session_uuid
                                        : "6F1B2B7C-34A4-4E0C-9B0A-1D4D8E2A9C10";
}
Transfers& transfers() { return g->transfers; }

std::atomic<uint32_t>* events_word() { return g ? &g->events : nullptr; }

bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status, bool watching) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) {
    if (!watching || pid <= 0) return false;
    const auto& last = g->exits[pid % kMaxProcs];
    if (last.pid != pid) return false;
    *execs = last.execs;
    *forks = last.forks;
    *status = last.status;
    *exited = true;
    return true;
  }
  *execs = p->execs;
  *forks = p->forks;
  *exited = p->exited;
  *status = p->status;
  return true;
}

int task_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && !p->exited ? p->task : -1;
}

// An exec closes the descriptors marked close-on-exec, as XNU's does. Without it a child kept
// them all: a parent that waits for its pipe's other end to close at the child's exec (a
// forkpty of a shell that reports a failed exec through such a pipe) waited until the child
// exited, and every program started by a daemon held that daemon's private files open.
// The guest's descriptors alone: from 900 up are ikernel's own (kevent's edge copies, the
// log at kLogFd, the private ones from fileport::kPrivate), which a new image keeps.
static void close_on_exec() {
  for (int fd = 0; fd < 900; ++fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0 || !(flags & FD_CLOEXEC) || kevent::backend_fd(fd)) continue;
    trap::net_fd_closed(fd);
    close(fd);
  }
}

void exec_image(const char* path_in, const char* const* argv_in, const char* const* envp_in) {
  // Copy everything that may live in the old image first.
  char path_buf[1024];
  snprintf(path_buf, sizeof path_buf, "%s", path_in);
  int argc = 0, nenv = 0;
  while (argv_in && argv_in[argc]) ++argc;
  while (envp_in && envp_in[nenv]) ++nenv;
  char** argv = static_cast<char**>(calloc(argc + 1, sizeof(char*)));
  char** envp = static_cast<char**>(calloc(nenv + 1, sizeof(char*)));
  for (int i = 0; i < argc; ++i) argv[i] = strdup(argv_in[i]);
  for (int i = 0; i < nenv; ++i) envp[i] = strdup(envp_in[i]);

  // Support #! shebang scripts (e.g. dpkg maintainer scripts, /var/jb CLI scripts).
  bool via_script = false;
  for (int depth = 0; g_sileo_enabled && depth < 4; ++depth) {
    char host_path[path::kMax];
    if (path::resolve(path_buf, true, host_path) != 0) break;
    int sfd = open(host_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) break;
    char hdr[256];
    ssize_t n = read(sfd, hdr, sizeof hdr - 1);
    close(sfd);
    if (n < 2 || hdr[0] != '#' || hdr[1] != '!') break;
    hdr[n] = '\0';
    char* nl = strpbrk(hdr, "\r\n");
    if (nl) *nl = '\0';
    char* p = hdr + 2;
    while (*p == ' ' || *p == '\t') ++p;
    if (!*p) break;
    char* interp = p;
    while (*p && *p != ' ' && *p != '\t') ++p;
    char* opt = nullptr;
    if (*p) {
      *p++ = '\0';
      while (*p == ' ' || *p == '\t') ++p;
      if (*p) {
        opt = p;
        char* end = opt + strlen(opt);
        while (end > opt && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
      }
    }
    const char* resolved_interp = interp;
    char check_host[path::kMax], in_jb[path::kMax];
    if (path::resolve(resolved_interp, true, check_host) != 0 || access(check_host, R_OK) != 0) {
      // An interpreter iOS does not have is the packages' own (/var/jb, or the jbroot).
      if (strcmp(interp, "/bin/sh") == 0 || strcmp(interp, "/bin/bash") == 0 ||
          strcmp(interp, "/usr/bin/env") == 0) {
        snprintf(in_jb, sizeof in_jb, "%s%s", g_jb, interp);
        if (path::resolve(in_jb, true, check_host) == 0 && access(check_host, R_OK) == 0)
          resolved_interp = in_jb;
      }
    }
    int extra = opt ? 2 : 1;
    int tail = argc > 1 ? argc - 1 : 0;
    int new_argc = extra + 1 + tail;
    char** new_argv = static_cast<char**>(calloc(static_cast<size_t>(new_argc + 1), sizeof(char*)));
    if (!new_argv) break;
    int idx = 0;
    new_argv[idx++] = strdup(resolved_interp);
    if (opt) new_argv[idx++] = strdup(opt);
    new_argv[idx++] = strdup(path_buf);
    for (int i = 1; i < argc; ++i) new_argv[idx++] = argv[i];
    if (argc > 0) free(argv[0]);
    free(argv);
    argv = new_argv;
    argc = new_argc;
    snprintf(path_buf, sizeof path_buf, "%s", resolved_interp);
    via_script = true;
  }


  close_on_exec();
  snprintf(g_exe_path, 1024, "%s", path_buf);
  snprintf(self().path, sizeof self().path, "%s", path_buf);
  set_comm(self(), path_buf);
  hold_image(path_buf);
  // Opt-in ElleKit / TweakInject injection. Rootless (--sileo --tweaks): SpringBoard and
  // every UIKit app. roothide (--roothide): the apps whose bundle identifiers
  // /private/var/idroid/tweak-apps.txt lists (an app extension goes with its app), and none
  // when it lists none. Off by default; a guest process setting DYLD_INSERT_LIBRARIES itself
  // does not activate managed injection.
  {
    self().tweak_injected = false;
    bool safe_mode_env = false;
    int insert_idx = -1;
    for (int i = 0; i < nenv; ++i) {
      if (strncmp(envp[i], "DYLD_INSERT_LIBRARIES=", 22) == 0) {
        insert_idx = i;
      } else if (strcmp(envp[i], "_SafeMode=1") == 0 || strcmp(envp[i], "_MSSafeMode=1") == 0) {
        safe_mode_env = true;
      }
    }

    auto is_tweak_target = [](const char* p) -> bool {
      if (strcmp(p, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0) return true;
      if (!strstr(p, ".app/")) return false;
      return strncmp(p, "/Applications/", 14) == 0 ||
             strncmp(p, "/System/Applications/", 21) == 0 ||
             strncmp(p, "/var/containers/Bundle/Application/", 35) == 0 ||
             strncmp(p, "/private/var/containers/Bundle/Application/", 43) == 0 ||
             strncmp(p, "/var/jb/Applications/", 21) == 0 ||
             strncmp(p, "/private/var/jb/Applications/", 29) == 0;
    };
    auto host_exists = [](const char* gpath) -> bool {
      char hp[path::kMax];
      return path::resolve(gpath, true, hp) == 0 && access(hp, R_OK) == 0;
    };
    auto dir_has_dylib = [](const char* gdir) -> bool {
      char hp[path::kMax];
      if (path::resolve(gdir, true, hp) != 0) return false;
      DIR* dir = opendir(hp);
      if (!dir) return false;
      bool found = false;
      while (dirent* e = readdir(dir)) {
        size_t l = strlen(e->d_name);
        if (l > 6 && strcmp(e->d_name + l - 6, ".dylib") == 0) {
          found = true;
          break;
        }
      }
      closedir(dir);
      return found;
    };

    // roothide: the executable's bundle is one the user picked.
    auto picked_app = [](const char* gpath) -> bool {
      char hp[path::kMax], id[256], list_hp[path::kMax];
      if (path::resolve(gpath, true, hp) != 0 || !bundle::executable_bundle_id(hp, id, sizeof id)) return false;
      if (path::resolve("/private/var/idroid/tweak-apps.txt", true, list_hp) != 0) return false;
      FILE* f = fopen(list_hp, "re");
      if (!f) return false;
      bool found = false;
      char line[512];
      size_t idn = strlen(id);
      while (!found && fgets(line, sizeof line, f)) {
        size_t n = strcspn(line, "\r\n");
        line[n] = 0;
        if (!n) continue;
        found = (n == idn && !memcmp(line, id, n)) || (idn > n && !memcmp(line, id, n) && id[n] == '.');
      }
      fclose(f);
      return found;
    };
    auto jb = [](const char* rel, char* out) -> const char* {
      snprintf(out, path::kMax, "%s%s", g_jb, rel);
      return out;
    };
    char jb_a[path::kMax], jb_b[path::kMax], jb_c[path::kMax];

    const bool tweaks_opt_in = (g_tweaks_enabled || g_roothide) && g_sileo_enabled;
    const bool is_springboard =
        strcmp(path_buf, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0;
    // The device's panel, having taken out the tweak that crashed SpringBoard (carryseed tweak
    // install), asks for tweaks again without a restart of iOS: this file ends safe mode.
    if (tweaks_opt_in && is_springboard && g) {
      char reset_hp[path::kMax], note_hp[path::kMax];
      if (path::resolve("/private/var/idroid/safe-mode-reset", false, reset_hp) == 0 && unlink(reset_hp) == 0) {
        g->sb_tweak_crashes.store(0, std::memory_order_release);
        {
          shm::Hold h(g->lock);
          g->sb_culprit[0] = 0;
          g->sb_culprit_exact = false;
        }
        if (path::resolve("/private/var/idroid/safe-mode.txt", false, note_hp) == 0) unlink(note_hp);
        logf("ikernel: safe mode reset");
      }
    }
    const bool safe_mode_active =
        tweaks_opt_in && g && g->sb_tweak_crashes.load(std::memory_order_acquire) >= 2;
    if (tweaks_opt_in && is_springboard && g) {
      const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      g->sb_last_exec_ns.store(now_ns, std::memory_order_release);
      uint32_t crashes = g->sb_tweak_crashes.load(std::memory_order_acquire);
      if (crashes >= 2) {
        char culprit[256] = {};
        bool exact = false;
        {
          shm::Hold h(g->lock);
          snprintf(culprit, sizeof culprit, "%s", g->sb_culprit);
          exact = g->sb_culprit_exact;
        }
        logf("ikernel: SpringBoard crashed %u times with tweaks (culprit: %s); booting SpringBoard in safe mode",
             crashes, culprit[0] ? culprit : "unknown");
        char dir_hp[path::kMax], part_hp[path::kMax], final_hp[path::kMax];
        if (path::resolve("/private/var/idroid", true, dir_hp) == 0) mkdir(dir_hp, 0755);
        if (path::resolve("/private/var/idroid/safe-mode.txt.part", false, part_hp) == 0 &&
            path::resolve("/private/var/idroid/safe-mode.txt", false, final_hp) == 0) {
          int sfd = open(part_hp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
          if (sfd >= 0) {
            char msg[384];
            int n = snprintf(msg, sizeof msg, "crashes=%u\nexact=%d\nculprit=%s\n",
                             crashes, exact ? 1 : 0, culprit[0] ? culprit : "unknown");
            if (n > 0) (void)write(sfd, msg, static_cast<size_t>(n));
            close(sfd);
            rename(part_hp, final_hp);
          }
        }
      }
    }

    if (tweaks_opt_in && !safe_mode_env && !safe_mode_active &&
        (g_roothide ? picked_app(path_buf) : is_tweak_target(path_buf)) &&
        !host_exists("/var/mobile/.eksafemode") &&
        !host_exists(jb("/var/mobile/.eksafemode", jb_a)) &&
        !host_exists(jb("/usr/lib/ellekit/.safemode", jb_a))) {
      const char* injector = nullptr;
      // roothide's TweakInject.dylib is a link that only its own tools can follow (to
      // /usr/lib/ellekit in the jbroot): ElleKit's injector is named directly there.
      if (!g_roothide && host_exists(jb("/usr/lib/TweakInject.dylib", jb_b)))
        injector = jb_b;
      else if (host_exists(jb("/usr/lib/ellekit/libinjector.dylib", jb_b)))
        injector = jb_b;
      if (injector && (dir_has_dylib(jb("/usr/lib/TweakInject", jb_a)) ||
                       (!g_roothide && dir_has_dylib(jb("/Library/MobileSubstrate/DynamicLibraries", jb_c))))) {
        bool injected = false;
        if (insert_idx >= 0) {
          if (strstr(envp[insert_idx] + 22, injector) != nullptr) {
            injected = true;
          } else {
            size_t need = strlen(envp[insert_idx]) + 1 + strlen(injector) + 1;
            char* updated = static_cast<char*>(malloc(need));
            if (updated) {
              snprintf(updated, need, "%s:%s", envp[insert_idx], injector);
              free(envp[insert_idx]);
              envp[insert_idx] = updated;
              injected = true;
            }
          }
        } else {
          char** new_envp = static_cast<char**>(realloc(envp, static_cast<size_t>(nenv + 2) * sizeof(char*)));
          if (new_envp) {
            envp = new_envp;
            size_t need = 22 + strlen(injector) + 1;
            char* entry = static_cast<char*>(malloc(need));
            if (entry) {
              snprintf(entry, need, "DYLD_INSERT_LIBRARIES=%s", injector);
              envp[nenv++] = entry;
              envp[nenv] = nullptr;
              injected = true;
            }
          }
        }
        if (injected) self().tweak_injected = true;
      }
    }

    // Optional package-owned auth compatibility code has its own loader, so it
    // cannot replace ElleKit's TweakInject.dylib. Some system apps, including
    // App Store, run from the Data volume after migration. Check that app's
    // bundle ID before treating its container path as a system auth target.
    auto is_data_appstore = [&](const char* p) -> bool {
      const char* prefix = "/var/containers/Bundle/Application/";
      const char* private_prefix = "/private/var/containers/Bundle/Application/";
      if (strncmp(p, prefix, strlen(prefix)) != 0 &&
          strncmp(p, private_prefix, strlen(private_prefix)) != 0) return false;
      const char* suffix = "/AppStore.app/AppStore";
      size_t length = strlen(p), suffix_length = strlen(suffix);
      if (length <= suffix_length || strcmp(p + length - suffix_length, suffix) != 0) return false;
      char hp[path::kMax], id[256];
      return path::resolve(p, true, hp) == 0 &&
             bundle::executable_bundle_id(hp, id, sizeof id) &&
             strcmp(id, "com.apple.AppStore") == 0;
    };
    // Only Apple system executables that use account and store services receive
    // it; ordinary tweaks keep the user-selected target policy above.
    if (g_sileo_enabled &&
        (strncmp(path_buf, "/System/", 8) == 0 || strncmp(path_buf, "/Applications/", 14) == 0 ||
         strncmp(path_buf, "/usr/libexec/", 13) == 0 || strncmp(path_buf, "/usr/sbin/", 10) == 0 ||
         is_data_appstore(path_buf))) {
      const char* base = strrchr(path_buf, '/');
      base = base ? base + 1 : path_buf;
      static constexpr const char* kAuthTargets[] = {
          "akd", "accountsd", "appleaccountd", "cdpd", "cloudd", "apsd", "ind",
          "identityservicesd", "mobileactivationd", "appstored", "amsaccountsd",
          "itunesstored", "amsengagementd", "storekitd", "jetpackassetd",
          "weatherd", "Preferences", "Setup", "familycircled", "AppStore", "MobileStore", "PurpleBuddy",
          "Weather", "WeatherWidget", "Stocks", "Music"};
      bool target = false;
      for (const char* name : kAuthTargets)
        if (strcmp(base, name) == 0) { target = true; break; }
      if (target && host_exists(jb("/usr/lib/carryseed-auth/AuthCompat.dylib", jb_b)) &&
          host_exists(jb("/usr/libexec/idroid-anisetted", jb_b)) &&
          host_exists(jb("/usr/libexec/idroid-nacd", jb_b)) &&
          host_exists(jb("/usr/lib/carryseed-auth/CarryseedAuth.dylib", jb_a))) {
        int idx = -1;
        for (int j = 0; j < nenv; ++j)
          if (strncmp(envp[j], "DYLD_INSERT_LIBRARIES=", 22) == 0) { idx = j; break; }
        if (idx >= 0 && !strstr(envp[idx] + 22, jb_a)) {
          size_t need = 22 + strlen(jb_a) + 1 + strlen(envp[idx] + 22) + 1;
          char* value = static_cast<char*>(malloc(need));
          if (value) {
            snprintf(value, need, "DYLD_INSERT_LIBRARIES=%s:%s", jb_a, envp[idx] + 22);
            free(envp[idx]);
            envp[idx] = value;
          }
        } else if (idx < 0) {
          char** next = static_cast<char**>(realloc(envp, static_cast<size_t>(nenv + 2) * sizeof(char*)));
          if (next) {
            envp = next;
            size_t need = 22 + strlen(jb_a) + 1;
            char* value = static_cast<char*>(malloc(need));
            if (value) {
              snprintf(value, need, "DYLD_INSERT_LIBRARIES=%s", jb_a);
              envp[nenv++] = value;
              envp[nenv] = nullptr;
            }
          }
        }
      }
    }

    // --develop (a device its user develops on): what SpringBoard and apps write to stderr and
    // stdout is kept in /private/var/idroid/logs/BUNDLE.log, the run before in
    // BUNDLE.previous.log, for `carryseed log`. launchd gives them /dev/null; only that is
    // replaced. NSLog writes to a stderr that is a file by itself. os_log does not, and is not
    // made to: with OS_ACTIVITY_DT_MODE a thread that logs composes its message in the
    // process, which takes dyld's lock, and a tweak whose constructor waits for such a
    // thread (CoreMotion's, in Graviboard 0.1.4) never returns, SpringBoard with it.
    // The other systems' Home Screens too, by the names the panel asks for (HOME_APPS there).
    auto home_screen_name = [](const char* p) -> const char* {
      static constexpr const char* kHome[] = {"PineBoard", "BreadBoard", "SurfBoard", "Carousel"};
      if (strncmp(p, "/System/Library/CoreServices/", 29) != 0) return nullptr;
      const char* base = strrchr(p, '/') + 1;
      for (const char* name : kHome)
        if (strcmp(base, name) == 0) return name;
      return nullptr;
    };
    const char* home_screen = g_develop ? home_screen_name(path_buf) : nullptr;
    if (g_develop && (home_screen || is_tweak_target(path_buf))) {
      char exe_hp[path::kMax], id[256] = {}, dir_hp[path::kMax];
      if (is_springboard) snprintf(id, sizeof id, "com.apple.springboard");
      else if (home_screen) snprintf(id, sizeof id, "com.apple.%s", home_screen);
      else if (path::resolve(path_buf, true, exe_hp) != 0 || !bundle::executable_bundle_id(exe_hp, id, sizeof id)) id[0] = 0;
      bool plain = id[0] != 0;
      for (const char* p = id; *p && plain; ++p)
        plain = isalnum(static_cast<unsigned char>(*p)) || *p == '.' || *p == '-' || *p == '_';
      auto null_or_closed = [](int fd) {
        struct stat st, null_st;
        if (fstat(fd, &st) != 0) return true;
        return S_ISCHR(st.st_mode) && stat("/dev/null", &null_st) == 0 && st.st_rdev == null_st.st_rdev;
      };
      if (plain && id[0] != '.' && path::resolve("/private/var/idroid/logs", false, dir_hp) == 0 && null_or_closed(2)) {
        mkdir(dir_hp, 0755);
        char log_hp[path::kMax + 320], previous_hp[path::kMax + 320];
        snprintf(log_hp, sizeof log_hp, "%s/%s.log", dir_hp, id);
        snprintf(previous_hp, sizeof previous_hp, "%s/%s.previous.log", dir_hp, id);
        rename(log_hp, previous_hp);
        // O_APPEND: the panel cuts a file that grew long, and writing goes on at its new end.
        int lfd = open(log_hp, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
        if (lfd >= 0) {
          const bool out_too = null_or_closed(1);
          dup2(lfd, 2);
          if (out_too) dup2(lfd, 1);
          if (lfd > 2) close(lfd);
        }
      }
    }
  }
  {
    // The host thread name shows the guest program in ps/top (15 characters).
    const char* base = strrchr(path_buf, '/');
    prctl(PR_SET_NAME, base ? base + 1 : path_buf, 0, 0, 0);
    log_program(base ? base + 1 : path_buf);
  }

  ILOG(kLoad, "exec %s: fd0 %s", path_buf, fcntl(0, F_GETFD) >= 0 ? "open" : "closed");
  iosurface::reset();
  gpu::reset();
  iosurface::process_gone(getpid());  // (the old image's)
  loader::reset_and_map_shared_cache(loader::shared_cache_dir());
  commpage::install();
  loader::Image exe;
  if (int e = loader::map_executable(path_buf, &exe)) {
    logf("ikernel: cannot load %s: errno %d", path_buf, e);
    on_exit(127 << 8);
    _exit(127);
  }
  // Set-user-ID and set-group-ID programs, as XNU's exec: the effective ids become the file's
  // owner and group when its mode has the bit (and it is another's), and the saved ids then
  // are the effective ones, whether or not they changed. A script's bits are not honored here
  // (the image is its interpreter's). The owner and mode are the guest's (darwin.h).
  {
    Cred& cr = self().cred;
    bool changed = false;
    char hp[path::kMax];
    struct stat st;
    if (!via_script && path::resolve(path_buf, true, hp) == 0 && stat(hp, &st) == 0) {
      darwin::apply_guest_mode(st, hp, -1, true);
      if ((st.st_mode & S_ISUID) && st.st_uid != cr.euid) cr.euid = st.st_uid, changed = true;
      if ((st.st_mode & S_ISGID) && st.st_gid != cr.egid) cr.egid = st.st_gid, changed = true;
    }
    cr.svuid = cr.euid;
    cr.svgid = cr.egid;
    self().sugid = changed;
    self().dyld_info_addr = 0;  // the new image's dyld says where its own is
    g_debug_info.dyld_infos = g_debug_info.entry = 0;
    self().dyld_info_size = 0;
    if (changed) ILOG(kLoad, "exec %s: set-id, euid %u egid %u", path_buf, cr.euid, cr.egid);
  }
  // The Sandbox policy puts a program into a sandbox as it is entered when its signature
  // names a profile, or when it is an app (those run in containers). "temporary-sandbox"
  // is the profile of daemons that have none of their own yet: it restricts nothing, and
  // such a process does not count as sandboxed (LaunchServices lets it map its database).
  static const char* const kProfileKeys[] = {"com.apple.private.sandbox.profile:embedded",
                                             "com.apple.private.sandbox.profile", "seatbelt-profiles"};
  bool profile = strstr(path_buf, "/var/containers/Bundle/Application/") != nullptr;
  char value[128];
  for (const char* key : kProfileKeys)
    if (trap::entitlement(path_buf, key, value, sizeof value) && strcmp(value, "temporary-sandbox")) profile = true;
  if (trap::entitlement(path_buf, "com.apple.private.security.container-required", value, sizeof value)) profile = true;
  if (profile) set_sandboxed();
  probes_enable(only_matches(path_buf));
  ThreadHost* th = current_thread();
  if (!th) th = thread_prepare();
  th->host_tid = static_cast<int32_t>(gettid());
  if (th->thread_port && ipc::kobject_of(th->thread_port) == mig::Kobj::kThread) {
    ipc::kobject_destroy(th->thread_port);
    ipc::port_deallocate(th->thread_port);
  }
  th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
  th->reply_port = 0;
  // An execve's call does not return to the old image: the thread is in no call.
  th->in_call = nullptr;
  th->call_state = 0;
  th->suspend_count = 0;
  th->stopped = 0;
  trap::reset_aio(false);
  trap::reset_map_with_linking();
  guest_signals_on_exec(th);
  threads::finish_exec();

  uint64_t lo, hi;
  uint64_t sp = loader::build_stack(exe, path_buf, argc, argv, envp, &lo, &hi, th->thread_port);
  loader::Image dyld;
  if (int e = loader::map_dylinker("/usr/lib/dyld", &dyld)) fatal("cannot load dyld: errno %d", e);

  if (dyld.image_info) set_dyld_info(dyld.image_info, dyld.image_info_size);
  g_debug_info.pid = self().pid;
  g_debug_info.program = reinterpret_cast<uint64_t>(g_exe_path);
  g_debug_info.threads = live_threads_table();
  g_debug_info.guest_hi = vm::guest_hi();
  const char* machine = identity::get().machine;
  snprintf(g_debug_info.system, sizeof g_debug_info.system, "%s",
           !strncmp(machine, "Watch", 5) ? "watchos" : !strncmp(machine, "RealityDevice", 13) ? "xros"
           : !strncmp(machine, "AppleTV", 7) || !strncmp(machine, "HomeAccessory", 13) ? "tvos" : "ios");
  __atomic_store_n(&g_debug_info.entry, dyld.entry, __ATOMIC_RELEASE);

  // posix_spawn with START_SUSPENDED: hold until task_resume/pid_resume.
  while (true) {
    uint32_t seq = self().suspend_seq.load();
    if (__atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) <= 0 &&
        !__atomic_load_n(&self().pid_suspended, __ATOMIC_ACQUIRE)) break;
    __atomic_store_n(&g_debug_info.hold, reinterpret_cast<uint64_t>(&self().suspend_count), __ATOMIC_RELEASE);
    shm::wait(&self().suspend_seq, seq, 100'000'000);  // (a debugger outside does not wake it)
  }
  g_debug_info.hold = 0;

  ILOG(kLoad, "exec %s: dyld %#llx sp %#llx", path_buf, (unsigned long long)dyld.entry,
       (unsigned long long)sp);
  threads::GuestRegs r{};
  r.pc = dyld.entry;
  r.sp = sp;
  idroid_enter_guest_regs(&r.x[0]);
}

void note_tweak_culprit(const char* dylib_name, bool from_backtrace) {
  if (!g || !dylib_name || !dylib_name[0]) return;
  if (!self().tweak_injected ||
      strcmp(self().path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") != 0)
    return;
  shm::Hold h(g->lock);
  if (g->sb_culprit_exact && !from_backtrace) return;
  snprintf(g->sb_culprit, sizeof g->sb_culprit, "%s", dylib_name);
  g->sb_culprit_exact = from_backtrace;
}

// The host thread that ends this process, 0 while it lives. What on_exit() takes apart, the other
// threads still use until the host has ended them: a wait of theirs would return that its semaphore
// is gone, and libdispatch ends on a breakpoint of its own then, so that the log showed that crash
// in place of the process's own end, or the parent was told of a signal for an exit. On XNU none
// of them gets back to its program once exit() has begun.
static std::atomic<int> g_ending{0};

void stay_if_ending() {
  const int by = g_ending.load(std::memory_order_acquire);
  if (by == 0 || by == gettid()) return;
  while (true) pause();  // (until the host ends the process)
}

void on_exit(int status) {
  int none = 0;
  if (!g_ending.compare_exchange_strong(none, gettid(), std::memory_order_acq_rel)) stay_if_ending();
  if (!g) return;
  if (self().pid == 1 || log_on(Log::kLoad))
    logf("ikernel: pid %d (%s) exits, status %#x", self().pid, self().path, status);
  if (self().tweak_injected &&
      strcmp(self().path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0) {
    int sig = status & 0x7f;
    if (sig == 4 || sig == 5 || sig == 6 || sig == 10 || sig == 11) {
      const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      const int64_t started = g->sb_last_exec_ns.load(std::memory_order_acquire);
      if (started > 0 && now_ns - started < 60LL * 1000000000LL) {
        uint32_t n = g->sb_tweak_crashes.fetch_add(1, std::memory_order_acq_rel) + 1;
        logf("ikernel: SpringBoard crashed on signal %d with tweaks (%u/2 before safe mode)",
             sig, n);
      } else {
        g->sb_tweak_crashes.store(0, std::memory_order_release);
        shm::Hold h(g->lock);
        g->sb_culprit[0] = 0;
        g->sb_culprit_exact = false;
      }
    } else if (status == 0) {
      g->sb_tweak_crashes.store(0, std::memory_order_release);
      shm::Hold h(g->lock);
      g->sb_culprit[0] = 0;
      g->sb_culprit_exact = false;
    }
  }
  {
    shm::Hold h(g->lock);
    self().status = status;
    mark_exited(self());
    if (Proc* parent = by_pid(self().ppid))
      __atomic_store_n(&parent->child_exited, 1, __ATOMIC_RELEASE);
  }
  shm::wake_all(&g->events);
  torch::on_process_exit();
  ipc::task_destroy(self().task, self().pid);
  shm::Hold h(g->lock);
  self().task_gone = true;
}

// Host memory pressure as the guest's memorystatus level (kern.memorystatus_level,
// memorystatus_get_level): XNU exposes available memory as a percentage of total memory
// (0..100, falling as pressure rises; the base answered a constant 80). iOS sheds processes
// itself when memory runs out, lowest priority first; ikernel has no memorystatus daemon,
// so pid 1, from poll_children, watches the host's MemAvailable and does it: below 20% the
// idle band (the priority runningboardd gives suspended apps and their helpers through
// memorystatus_control), below 12% on-demand extensions and apps in the background too, and
// below 6% non-core system daemons. Without it every app opened stayed in memory until the
// whole system ran short and new processes (Safari's web content) hung. Core daemons
// (including iDroid's own installer and DNS daemons), active camera capture, and the
// foreground app are never shed.
int32_t memorystatus_level() { return g ? g->mem_level.load() : 80; }
int32_t will_shutdown() { return g ? g->will_shutdown.load() : 0; }
void set_will_shutdown(int32_t v) {
  if (g) g->will_shutdown = v;
}

bool set_jetsam_priority(int32_t pid, int32_t priority) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  p->jetsam_set = true;
  p->jetsam_priority = priority;
  return true;
}

bool is_protected_daemon(const char* path) {
  if (!path || !*path) return false;
  static constexpr std::string_view kProtectedPaths[] = {
      "/usr/libexec/idroid-installd",
      "/usr/libexec/idroid-dns",
      "/usr/libexec/cameracaptured",
  };
  const std::string_view p(path);
  for (std::string_view prot : kProtectedPaths)
    if (p == prot) return true;
  // Core system daemons matching fwprep's launchdCoreKeepLabels and macCoreDaemons sets,
  // matched by full executable basename rather than 16-byte truncated p.comm (which would
  // truncate containermanagerd, iconservicesagent, MobileFileIntegrity, etc.).
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  static constexpr std::string_view kCore[] = {
      "launchd",              "SpringBoard",         "backboardd",       "runningboardd",
      "configd",              "logd",                "tccd",             "securityd",
      "notifyd",              "distnoted",           "fseventsd",        "containermanagerd",
      "cfprefsd",             "lsd",                 "trustd",           "timed",
      "powerd",               "powerexceptionsd",    "UserEventAgent",   "mDNSResponder",
      "audiomxd",             "iconservicesagent",   "pkd",              "fontservicesd",
      "keybagd",              "usermanagerd",        "MobileFileIntegrity", "apfs_iosd",
      "syslogd",              "bluetoothd",          "wifid",            "WirelessRadioManager",
      "PerfPowerServices",    "seld",                "aonsensed",        "dhcp6d",
      "sntpd",                "ClarityBoard",        "checkerboard",     "idroid-installd",
      "idroid-dns",           "cameracaptured",
      // macOS core session, input, display, directory, and sandbox daemons.
      "WindowServer",         "hidd",                "opendirectoryd",   "diskarbitrationd",
      "logind",               "loginwindow",         "coreaudiod",       "iconservicesd",
      "launchservicesd",      "coreservicesd",       "secinitd",         "coreauthd",
      "amfid",                "pboard",              "xpcproxy",
      // visionOS core compositor, spatial, and experience daemons.
      "SurfBoard",            "wakeboardd",          "polarisd",         "arkitd",
      "userexperiencemanagerd",
  };
  for (std::string_view k : kCore)
    if (base == k) return true;
  return false;
}

int pressure_tier(const char* path, int available_pct, bool has_priority, int priority) {
  if (!path || !*path || available_pct >= 20 || is_protected_daemon(path)) return -1;
  const std::string_view exe(path);
  const bool severe = available_pct < 6;
  // A page can still own a rendering or network process after runningboardd
  // assigns it idle priority. Killing that helper leaves the app in front with
  // a blank view. As in iDroid #1862, defer these helpers to severe pressure.
  if (exe.starts_with("/System/Library/") &&
      (exe.ends_with("/com.apple.WebKit.WebContent") ||
       exe.ends_with("/com.apple.WebKit.WebContent.EnhancedSecurity") ||
       exe.ends_with("/com.apple.WebKit.Networking") ||
       exe.ends_with("/com.apple.WebKit.GPU")))
    return severe ? 2 : -1;
  if (has_priority && priority <= 0) return 0;
  if (available_pct >= 12) return -1;
  if (exe.find(".appex/") != std::string_view::npos) return 1;
  if (exe.find(".app/") != std::string_view::npos)
    return has_priority && priority < 100 ? 2 : -1;
  if (severe && (exe.starts_with("/usr/libexec/") || exe.starts_with("/System/Library/"))) return 3;
  return -1;
}

namespace {

void shed_under_pressure() {
  static std::atomic<int64_t> last_ns{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  // Claim this second's look only when actually taking it: poll_children runs on every
  // process event, and stamping the time on every call would push the next look out forever
  // exactly while events churn.
  int64_t last = last_ns.load();
  if (now - last < 1000000000LL) return;
  if (!last_ns.compare_exchange_strong(last, now)) return;

  long total_kb = 0, avail_kb = 0;
  if (FILE* f = fopen("/proc/meminfo", "r")) {
    char line[128];
    while (fgets(line, sizeof line, f)) {
      if (sscanf(line, "MemTotal: %ld", &total_kb) == 1) continue;
      if (sscanf(line, "MemAvailable: %ld", &avail_kb) == 1) break;
    }
    fclose(f);
  }
  if (total_kb <= 0) return;
  long pct = avail_kb * 100 / total_kb;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  g->mem_level = static_cast<int32_t>(pct);
  if (pct >= 20) return;
  const bool low = pct < 12, severe = pct < 6;

  // As XNU's jetsam: the idle band first (priority 0, where runningboardd puts a suspended
  // app and its WebKit processes), then, as memory keeps falling, extensions and apps in the
  // background (below 100, the foreground app's priority here), then non-core daemons.
  struct Victim {
    int32_t pid;
    int32_t host;
    int tier;
    int32_t priority;
    char path[sizeof(Proc::path)];
  };
  // Only pid 1 selects victims. A static buffer avoids reserving hundreds
  // of KiB of TLS in every guest thread. A slow scan must not overlap the
  // next tick, since it also updates the per-executable cooldown table.
  static std::atomic_flag scanning = ATOMIC_FLAG_INIT;
  if (scanning.test_and_set(std::memory_order_acquire)) return;
  struct EndScan {
    ~EndScan() { scanning.clear(std::memory_order_release); }
  } end_scan;
  static Victim victims[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs) {
      if (!p.used || p.exited || p.host_pid <= 0 || p.pid == 1) continue;
      const int tier = pressure_tier(p.path, pct, p.jetsam_set, p.jetsam_priority);
      if (tier < 0) continue;
      victims[n].pid = p.pid;
      victims[n].host = p.host_pid;
      victims[n].tier = tier;
      victims[n].priority = p.jetsam_set ? p.jetsam_priority : 0;
      snprintf(victims[n].path, sizeof victims[n].path, "%s", p.path);
      ++n;
    }
  }
  // Within a tier, the lowest priority, then the longest running (the lowest pid), first.
  std::sort(victims, victims + n, [](const Victim& a, const Victim& b) {
    if (a.tier != b.tier) return a.tier < b.tier;
    if (a.priority != b.priority) return a.priority < b.priority;
    return a.pid < b.pid;
  });
  // A batch a tick, lowest tier first. Shed processes come back (chronod respawns a shed
  // widget extension), so not the same path twice in 20 s: re-killing it each second is churn,
  // not relief. Capacity 512 (> 20 s * 16 severe kills/s = 320), only expired slots reused,
  // and entries are recorded only after a successful kill.
  constexpr int kCooldownCap = 512;
  constexpr int64_t kCooldownNs = 20000000000LL;
  static struct {
    uint64_t hash;
    int64_t at_ns;
  } shed[kCooldownCap];
  // An app frees hundreds of megabytes: a few a second, the rest at the next look if
  // memory is still short.
  const int budget = severe ? 16 : low ? 8 : 4;
  int killed = 0;
  {
    for (int i = 0; i < n && killed < budget; ++i) {
      uint64_t vh = 1469598103934665603ull;
      for (const char* s = victims[i].path; *s; ++s) {
        vh ^= static_cast<uint8_t>(*s);
        vh *= 1099511628211ull;
      }
      if (vh == 0) vh = 1;
      bool recent = false;
      int free_slot = -1;
      for (int j = 0; j < kCooldownCap; ++j) {
        if (shed[j].hash == vh && now - shed[j].at_ns < kCooldownNs) {
          recent = true;
          break;
        }
        if (free_slot < 0 && (shed[j].hash == 0 || now - shed[j].at_ns >= kCooldownNs))
          free_slot = j;
      }
      if (recent) continue;
      // Sorting and cooldown checks run unlocked. An app may have resumed,
      // exited or exec'd since selection. Recheck while holding the table lock.
      {
        shm::Hold h(g->lock);
        Proc* p = by_pid(victims[i].pid);
        if (!p || p->exited || p->host_pid != victims[i].host ||
            strcmp(p->path, victims[i].path) != 0 ||
            pressure_tier(p->path, pct, p->jetsam_set, p->jetsam_priority) != victims[i].tier)
          continue;
        if (::kill(p->host_pid, SIGKILL) != 0) continue;
      }
      ++killed;
      if (free_slot >= 0) {
        shed[free_slot].hash = vh;
        shed[free_slot].at_ns = now;
      }
      logf("ikernel: jetsam: pid %d (%s, host %d) shed at memory level %d (available %ld of %ld kB)",
           victims[i].pid, victims[i].path, victims[i].host, g->mem_level.load(), avail_kb, total_kb);
    }
  }
}

}  // namespace

struct Child {
  int slot;
  pid_t host;
  int32_t pid;
  bool adopted;
};

// A host signal can end the process without guest exit handling. Leave a
// direct child's status for wait4. An adopted child has no launchd job to
// collect it, even when it exited normally before the handoff.
static bool child_exited(const Child& child, bool terminating = false) {
  siginfo_t si{};
  int options = WEXITED | (terminating ? 0 : WNOHANG) | (child.adopted ? 0 : WNOWAIT);
  if (waitid(P_PID, static_cast<id_t>(child.host), &si, options) != 0 || si.si_pid == 0) return false;
  int task;
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[child.slot];
    if (!p.used || p.pid != child.pid || p.host_pid != child.host || p.ppid != self().pid) return true;
    if (p.exited && !child.adopted) return true;
    if (!p.exited) {
      logf("ikernel: pid %d (%s, host %d) ended without notice: %s %d", p.pid, p.path, child.host,
           si.si_code == CLD_EXITED ? "exit status" : "host signal", si.si_status);
      p.status = si.si_code == CLD_EXITED ? (si.si_status & 0xff) << 8 : linux_signal_to_darwin(si.si_status) & 0x7f;
      mark_exited(p);
    }
    if (child.adopted) p.used = false;
    task = take_task(p);
  }
  if (task >= 0) ipc::task_destroy(task, child.pid);
  torch::release_process(child.host);
  iosurface::process_gone(child.host);
  shm::wake_all(&g->events);
  return true;
}

bool poll_children() {
  static thread_local Child kids[kMaxProcs];
  int hosts[kMaxProcs]{};
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (!p.used || (p.exited && !p.adopted) || p.ppid != self().pid || p.host_pid <= 0) continue;
      hosts[k] = p.host_pid;
      kids[n++] = {k, p.host_pid, p.pid, p.adopted};
    }
  }
  kevent::watch_children(hosts);
  bool running = false;
  for (int i = 0; i < n; ++i)
    if (!child_exited(kids[i])) running = true;
  if (self().pid == 1) shed_under_pressure();
  return running;
}

// Both execve and POSIX_SPAWN_SETEXEC replace the current address space.
static bool begin_exec(char** argv, char** envp) {
  stay_if_ending();
  if (!threads::kill_others()) {
    for (char** v : {argv, envp}) {
      for (char** s = v; *s; ++s) free(*s);
      free(v);
    }
    return false;
  }
  kevent::reset_after_exec();
  trap::reset_sync_after_fork();
  return true;
}

// Resolve file actions in order before modifying a live process. In
// particular SETEXEC cannot roll back thread retirement or overwritten fds.
// Hold each open file once (O_CREAT|O_EXCL, FIFOs), outside the guest range.
struct ExecFiles {
  struct Change { int target, source; };
  std::vector<Change> changes;
  std::vector<int> held;
  std::string cwd;

  ~ExecFiles() { for (int fd : held) close(fd); }

  int prepare(uint64_t fa) {
    if (!vm::range_in_guest(fa, 8)) return d::EFAULT_;
    int count;
    memcpy(&count, reinterpret_cast<const void*>(fa + 4), 4);
    if (count < 0 || count > 256) return d::EINVAL_;
    if (count && !vm::range_in_guest(fa + 8, count * 1040)) return d::EFAULT_;
    for (int i = 0; i < count; ++i) {
      const auto* act = reinterpret_cast<const uint8_t*>(fa + 8 + i * 1040);
      int type, fd, target;
      memcpy(&type, act, 4);
      memcpy(&fd, act + 4, 4);
      target = fd;
      if (type == 2 || type == 4) memcpy(&target, act + 8, 4);
      const char* base = cwd.empty() ? nullptr : cwd.c_str();
      if (type == 5) {  // CHDIR
        char hp[path::kMax], gp[path::kMax];
        if (int e = path::resolve(reinterpret_cast<const char*>(act + 8), true, hp, gp, base)) return e;
        struct stat st;
        if (stat(hp, &st) < 0) return d::err(errno);
        if (!S_ISDIR(st.st_mode)) return d::ENOTDIR_;
        if (access(hp, X_OK)) return d::err(errno);
        cwd = gp;
        continue;
      }
      if (target < 0 || target >= fileport::kPrivate || is_kernel_fd(target)) return d::EBADF_;
      int source = -1;
      if (type == 0 || type == 4) {
        int got;
        if (type == 0) {  // OPEN
          int flags;
          uint16_t mode;
          memcpy(&flags, act + 8, 4);
          memcpy(&mode, act + 12, 2);
          const char* name = reinterpret_cast<const char*>(act + 14);
          char hp[path::kMax];
          if (int e = path::resolve(name, !(flags & (d::O_NOFOLLOW_ | d::O_SYMLINK_)), hp, nullptr, base))
            return e;
          int host_flags = d::open_flags_to_linux(flags, hp);
          if (path::has_nofollow_prefix(name)) host_flags |= O_NOFOLLOW;
          got = open(hp, host_flags | O_CLOEXEC, mode);
          if (got < 0) return d::err(errno);
        } else {  // FILEPORT_DUP2: the name belongs to the caller.
          uint64_t key = 0;
          if (ipc::kobject_of(static_cast<uint32_t>(fd), &key) != mig::Kobj::kFileport) return d::EBADF_;
          got = fileport::copy(key);
          if (got < 0) return d::EBADF_;
        }
        source = fcntl(got, F_DUPFD_CLOEXEC, fileport::kPrivate);
        int err = errno;
        close(got);
        if (source < 0) return d::err(err);
        held.push_back(source);
      } else if (type == 2 || type == 3) {  // DUP2 or INHERIT
        if (fd < 0 || fd >= fileport::kPrivate || is_kernel_fd(fd)) return d::EBADF_;
        bool open = fcntl(fd, F_GETFD) >= 0;
        for (auto it = changes.rbegin(); it != changes.rend(); ++it) {
          if (it->target == fd) { open = it->source >= 0; break; }
        }
        if (!open) return d::EBADF_;
        source = fd;
      } else if (type != 1) {
        ILOG(kMissing, "posix_spawn file action %d", type);
        continue;
      }
      changes.push_back({target, source});
    }
    return 0;
  }

  void apply(bool* keep) {
    if (!cwd.empty() && path::chdir(cwd.c_str())) _exit(127);
    for (auto [fd, source] : changes) {
      if (fd < 1024) keep[fd] = source >= 0;
      if (source == fd) {
        int flags = fcntl(fd, F_GETFD);
        if (flags < 0 || fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) < 0) _exit(127);
        continue;
      }
      if (source >= 0 && dup2(source, fd) < 0) _exit(127);
      if (source >= 0 && source < fileport::kPrivate) kevent::fd_duplicated(source, fd);
      else kevent::fd_gone(fd);
      trap::net_fd_closed(fd);
      if (source < 0) close(fd);
      else if (source < fileport::kPrivate) trap::necp_duplicated(source, fd);
    }
  }
};

// posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* adesc,
//             char** argv, char** envp)
trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[1]);
  if (int e = path::resolve(gpath, true, hpath)) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
  if (int e = acl::check(hpath, -1, acl::kExecute)) return trap::Sys::fail(e);

  short flags = 0;
  uint64_t fa = 0, pa = 0;
  uint32_t sigdefault = 0;
  uint32_t sigmask = 0;
  int32_t spawn_pgroup = 0;
  uint32_t persona[4] = {};
  bool have_persona = false;
  uint32_t posix_cred[3] = {};
  bool have_posix_cred = false;
  bool spawn_sandbox = false;
  char spawn_container[512] = {};
  if (a[2]) {
    const uint64_t* desc = reinterpret_cast<const uint64_t*>(a[2]);
    uint64_t attr = desc[1];
    fa = desc[3];
    pa = desc[5];
    if (desc[6] >= 8 && desc[7] && !identity::mac()) {
      // _posix_spawn_mac_policy_extensions: {alloc, count, {policy name[128], data, length}...}.
      // Data for the "Sandbox" policy is sandbox_spawnattrs_t: container length at +0x0c and
      // null-terminated container path at +0x50 (_sandbox_spawnattrs_setcontainer).
      // On macOS, Seatbelt profiles live as .sb files compiled in user space (secinitd /
      // libsandbox) rather than built-in kernel profiles applied at exec; skipping
      // sandbox_spawnattrs_t lets secinitd + user containermanagerd assign the user's
      // container and apply App Sandbox after exec.
      const uint8_t* mx = reinterpret_cast<const uint8_t*>(desc[7]);
      int32_t count;
      memcpy(&count, mx + 4, 4);
      for (int32_t i = 0; i < count && 8 + (i + 1) * 144ull <= desc[6]; ++i) {
        const uint8_t* ent = mx + 8 + i * 144ull;
        if (!strncmp(reinterpret_cast<const char*>(ent), "Sandbox", 128)) {
          spawn_sandbox = true;
          uint64_t sdata = 0, slen = 0;
          memcpy(&sdata, ent + 128, 8);
          memcpy(&slen, ent + 136, 8);
          if (sdata && slen > 0x50 && vm::range_in_guest(sdata, 0x51)) {
            uint32_t clen = 0;
            memcpy(&clen, reinterpret_cast<const void*>(sdata + 0x0c), 4);
            if (clen > 0 && clen < sizeof(spawn_container) && 0x50ull + clen <= slen &&
                vm::range_in_guest(sdata + 0x50, clen)) {
              memcpy(spawn_container, reinterpret_cast<const void*>(sdata + 0x50), clen);
              spawn_container[clen] = 0;
            } else {
              const char* cp = reinterpret_cast<const char*>(sdata + 0x50);
              if (cp[0] == '/') {
                uint64_t maxn = slen - 0x50;
                if (maxn >= sizeof(spawn_container)) maxn = sizeof(spawn_container) - 1;
                size_t n = strnlen(cp, static_cast<size_t>(maxn));
                memcpy(spawn_container, cp, n);
                spawn_container[n] = 0;
              }
            }
          }
        }
      }
    }
    if (desc[10] >= 16 && desc[11]) {
      // _posix_spawn_persona_info: id, flags, uid, gid, ...
      memcpy(persona, reinterpret_cast<void*>(desc[11]), 16);
      have_persona = true;
      ILOG(kLoad, "posix_spawn %s: persona id %u flags %#x uid %u gid %u", gpath, persona[0], persona[1],
           persona[2], persona[3]);
    }
    if (desc[12] >= 12 && desc[13]) {
      // _posix_spawn_posix_cred_info: flags, uid, gid, ... Only root starts a program as
      // someone else, as with setuid.
      memcpy(posix_cred, reinterpret_cast<void*>(desc[13]), 12);
      if ((posix_cred[0] & 0x30000) && cred().euid != 0) return trap::Sys::fail(d::EPERM_);
      have_posix_cred = true;
      ILOG(kLoad, "posix_spawn %s: posix cred flags %#x uid %u gid %u", gpath, posix_cred[0], posix_cred[1],
           posix_cred[2]);
    }
    if (attr) {
      // Darwin _posix_spawnattr: psa_flags (+0), psa_sigdefault (+4), psa_sigmask (+8), psa_pgroup (+12).
      memcpy(&flags, reinterpret_cast<void*>(attr), 2);
      memcpy(&sigdefault, reinterpret_cast<uint8_t*>(attr) + 4, 4);
      memcpy(&sigmask, reinterpret_cast<uint8_t*>(attr) + 8, 4);
      memcpy(&spawn_pgroup, reinterpret_cast<uint8_t*>(attr) + 12, 4);
    }
  }
  bool setexec = flags & 0x40;
  std::optional<ExecFiles> files;
  if (setexec) {
    // IPC relies on the process persona remaining fixed once published.
    if (have_persona) return trap::Sys::fail(d::ENOTSUP_);
    if (int e = loader::check_executable(gpath, g_sileo_enabled)) return trap::Sys::fail(e);
    if (fa) {
      if (int e = files.emplace().prepare(fa)) return trap::Sys::fail(e);
    }
  }
  const bool want_setpgroup = (flags & 0x02) && !(flags & 0x400);
  if (want_setpgroup) {
    if (spawn_pgroup < 0) return trap::Sys::fail(d::EINVAL_);
    if (setexec) {
      // XNU ends the process when SETEXEC cannot set the group (tests/abi/spawn_group.c).
      // Check before changing credentials, ports or files, and never enter the new image.
      if (proc::setpgid(0, spawn_pgroup).err) trap::guest_crashed(SIGKILL);
    } else if (spawn_pgroup > 0) {
      shm::Hold h(g->lock);
      int32_t self_sid = self().sid ? self().sid : kProcessGroup;
      bool found = false;
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == spawn_pgroup &&
            (p.sid ? p.sid : kProcessGroup) == self_sid && p.host_pgid > 0) {
          found = true;
          break;
        }
      }
      if (!found) {
        Proc* leader = by_pid(spawn_pgroup);
        if (leader && !leader->exited &&
            (leader->sid ? leader->sid : kProcessGroup) == self_sid && leader->host_pid > 0)
          found = true;
      }
      if (!found) return trap::Sys::fail(d::EPERM_);
    }
  }
  char** argv = copy_strings(a[3]);
  const char* added[20];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[4], added, nadded);
  if (!spawn_container[0] && envp) {
    // Fallback when launchd/runningboardd passes the app's Data container via
    // CFFIXED_USER_HOME or HOME without sandbox_spawnattrs_setcontainer.
    auto is_container_home = [](const char* v) {
      return strncmp(v, "/private/var/mobile/Containers/Data/", 36) == 0 ||
             strncmp(v, "/var/mobile/Containers/Data/", 28) == 0 ||
             strncmp(v, "/private/var/containers/Data/", 29) == 0;
    };
    const char* found = nullptr;
    for (char** s = envp; *s; ++s) {
      if (strncmp(*s, "CFFIXED_USER_HOME=", 18) == 0 && is_container_home(*s + 18)) {
        found = *s + 18;
        break;
      }
      if (!found && strncmp(*s, "HOME=", 5) == 0 && is_container_home(*s + 5)) found = *s + 5;
    }
    if (found) snprintf(spawn_container, sizeof spawn_container, "%s", found);
  }

  int32_t pid;
  int slot;   // the child's task
  int pslot;  // its process table slot
  if (setexec) {
    if (!begin_exec(argv, envp)) return trap::Sys::fail(d::EAGAIN_);
    pid = self().pid;
    slot = self().task;
    pslot = g_self;
    if (have_posix_cred) {
      shm::Hold h(g->lock);
      adopt_posix_cred(self(), posix_cred);
    }
    if (spawn_sandbox) self().sandboxed = true;
    // POSIX_SPAWN_START_SUSPENDED holds a program put in place of this one too: xpcproxy starts
    // an app that waits for a debugger so.
    if (flags & 0x80) __atomic_store_n(&self().suspend_count, 1, __ATOMIC_RELEASE);
    if (spawn_container[0]) {
      shm::Hold h(g->lock);
      snprintf(self().container, sizeof self().container, "%s", spawn_container);
    }
  } else {
    if (guest_sigchld_autoreap()) reap_auto_reaped_children();
    shm::Hold h(g->lock);
    pslot = -1;
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.start_abstime = commpage::absolute_time();
    p.sandboxed = self().sandboxed || spawn_sandbox;
    if (spawn_container[0]) snprintf(p.container, sizeof p.container, "%s", spawn_container);
    else memcpy(p.container, self().container, sizeof p.container);
    if (have_persona) adopt_persona(p, persona);
    if (have_posix_cred) adopt_posix_cred(p, posix_cred);
    self().forks++;
    p.task = slot;
    p.suspend_count = (flags & 0x80) ? 1 : 0;  // POSIX_SPAWN_START_SUSPENDED
    snprintf(p.path, sizeof p.path, "%s", gpath);
    set_comm(p, gpath);
  }

  // Port actions: special ports for the child (TASK_BOOTSTRAP_PORT, ...).
  if (pa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(pa) + 4, 4);
    for (int i = 0; i < count && i < 4096; ++i) {  // a job with many services has hundreds (watch ports)
      const uint8_t* act = reinterpret_cast<const uint8_t*>(pa) + 8 + i * 24;
      int type, which;
      uint32_t port;
      memcpy(&type, act, 4);
      memcpy(&port, act + 8, 4);
      memcpy(&which, act + 20, 4);
      ILOG(kLoad, "posix_spawn %s: port action type %d port %#x which %d", gpath, type, port, which);
      if (type == 0) ipc::special_port_set(slot, which, port);          // PSPA_SPECIAL
      else if (type == 2) {                                             // PSPA_AU_SESSION
        uint64_t asid = 0;
        if (ipc::kobject_of(port, &asid) == mig::Kobj::kAuditSession && asid) {
          shm::Hold h(g->lock);
          g->procs[pslot].asid = static_cast<int32_t>(asid);
        }
      } else if (type == 4) ipc::registered_set(slot, which, port);     // PSPA_REGISTERED_PORTS
      else ILOG(kMissing, "posix_spawn port action type %d", type);
    }
  }

  auto finish = [&](trap::Sys result) {
    for (char** s = argv; *s; ++s) free(*s);
    for (char** s = envp; *s; ++s) free(*s);
    free(argv);
    free(envp);
    return result;
  };
  pid_t host = setexec ? 0 : fork_guest();
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid, 0);
    return finish(trap::Sys::fail(d::err(e)));
  }
  if (host > 0) {
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[pslot];
      if (p.used && p.pid == pid) p.host_pid = host;
    }
    shm::wake_all(&g->events);
    if (want_setpgroup) {
      trap::Sys pr = proc::setpgid(pid, spawn_pgroup);
      if (pr.err) {
        int32_t want_pgid = spawn_pgroup ? spawn_pgroup : pid;
        if (proc::pgid_of(pid) != want_pgid) {
          ::kill(host, SIGKILL);
          int st = 0;
          while (waitpid(host, &st, 0) < 0 && errno == EINTR) {}
          discard_child(pslot, slot, pid, host);
          return finish(pr);
        }
      }
    }
    if (a[0]) memcpy(reinterpret_cast<void*>(a[0]), &pid, 4);
    ILOG(kTrap, "  posix_spawn %s -> pid %d (host %d, task %d)", gpath, pid, host, slot);
    return finish(trap::Sys::ok());
  }

  // Child (or exec in place).
  if (!setexec) {
    become(pslot);
    {
      shm::Hold h(g->lock);
      g->procs[pslot].host_pid = getpid();
    }
    ipc::become_task(slot);
    threads::reset_after_fork();
    g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
    kevent::reset_after_fork();
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    mapeof::reset_after_fork();
    iokit::reset_after_fork();
    trap::reset_sync_after_fork();
    guest_signals_on_fork(current_thread());
    trap::necp_reset(trap::NecpReset::Spawn);
  }
  bool keep[1024] = {};
  if (files) {
    files->apply(keep);
    files.reset();  // exec_image never returns to run local destructors.
  } else if (fa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(fa) + 4, 4);
    for (int i = 0; i < count && i < 256; ++i) {
      const uint8_t* act = reinterpret_cast<const uint8_t*>(fa) + 8 + i * 1040;
      int type, fd;
      memcpy(&type, act, 4);
      memcpy(&fd, act + 4, 4);
      if (type == 4) {
        // FILEPORT_DUP2 (posix_spawn_file_actions_add_fileportdup2_np): the file a fileport
        // of the caller's stands for becomes descriptor nfd. `fd` is the port's name here.
        // launchd gives a job started for a connection (inetdCompatibility: sshd) its socket
        // so, as its standard input and output.
        int nfd;
        memcpy(&nfd, act + 8, 4);
        uint64_t key = 0;
        int got = ipc::kobject_of(static_cast<uint32_t>(fd), &key) == mig::Kobj::kFileport ? fileport::copy(key) : -1;
        if (got < 0 || nfd < 0 || nfd >= 1024 || is_kernel_fd(nfd)) {
          ILOG(kMissing, "posix_spawn %s: fileport %#x for descriptor %d: no file", gpath, fd, nfd);
          if (got >= 0) close(got);
          continue;
        }
        keep[nfd] = true;
        if (got != nfd) {
          if (dup2(got, nfd) >= 0) {
            trap::net_fd_closed(nfd);
          }
          close(got);
        }
        continue;
      }
      if (type >= 0 && type <= 3 && is_kernel_fd(fd)) continue;
      if (type == 2) {
        int nfd;
        memcpy(&nfd, act + 8, 4);
        if (is_kernel_fd(nfd)) continue;
        if (nfd >= 0 && nfd < 1024) keep[nfd] = true;
      } else if (fd >= 0 && fd < 1024 && type != 1) keep[fd] = true;
      if (type == 1) {
        trap::net_fd_closed(fd);
      }
      switch (type) {
        case 0: {  // OPEN
          int oflag;
          uint16_t mode;
          memcpy(&oflag, act + 8, 4);
          memcpy(&mode, act + 12, 2);
          char hp[path::kMax];
          const char* gpth = reinterpret_cast<const char*>(act + 14);
          if (path::resolve(gpth, !(oflag & (d::O_NOFOLLOW_ | d::O_SYMLINK_)), hp) == 0) {
            int lflags = d::open_flags_to_linux(oflag, hp);
            if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
            int nfd = open(hp, lflags, mode);
            if (nfd >= 0 && nfd != fd) {
              if (dup2(nfd, fd) >= 0) {
                trap::net_fd_closed(fd);
              }
              close(nfd);
            }
          }
          break;
        }
        case 1: close(fd); break;                                      // CLOSE
        case 2: {  // DUP2
          int nfd;
          memcpy(&nfd, act + 8, 4);
          if (dup2(fd, nfd) >= 0 && fd != nfd) {
            trap::net_fd_closed(nfd);
            trap::necp_duplicated(fd, nfd);
          }
          break;
        }
        case 3: { int fl = fcntl(fd, F_GETFD); if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC); break; }
        case 5: path::chdir(reinterpret_cast<const char*>(act + 8)); break;  // CHDIR
        default: ILOG(kMissing, "posix_spawn file action %d", type); break;
      }
    }
  }
  if (flags & 0x4000) {  // CLOEXEC_DEFAULT: descriptors no action named are closed
    for (int fd = 0; fd < 1024; ++fd)
      if (!keep[fd] && fd != kLogFd && !kevent::backend_fd(fd)) {
        if (setexec) kevent::fd_gone(fd);
        trap::net_fd_closed(fd);
        close(fd);
      }
  }
  if (flags & 0x400) (void)proc::setsid();  // POSIX_SPAWN_SETSID
  else if (want_setpgroup && !setexec) (void)proc::setpgid(0, spawn_pgroup);  // also set by the parent
  if (flags & 0x04) {  // POSIX_SPAWN_SETSIGDEF: reset specified signals to SIG_DFL
    guest_signals_reset_default(sigdefault);
  }
  if (flags & 0x08) {  // POSIX_SPAWN_SETSIGMASK: apply signal mask
    guest_signals_set_mask(current_thread(), sigmask);
  }
  if (setexec) note_exec();
  trap::necp_reset(trap::NecpReset::Exec);
  exec_image(gpath, argv, envp);
}

// fork(): the child is a copy of this process (the host's fork) with only the calling
// thread, as a new task with an empty port space that inherits the special ports.
// Returns the child's pid and 0 to the parent, and (anything, 1) to the child.
trap::Sys fork() {
  if (guest_sigchld_autoreap()) reap_auto_reaped_children();
  int32_t pid;
  int slot, pslot = -1;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.start_abstime = commpage::absolute_time();
    p.sandboxed = self().sandboxed;
    p.sugid = self().sugid;
    p.dyld_info_addr = self().dyld_info_addr;  // the same memory, so the same dyld state
    p.dyld_info_size = self().dyld_info_size;
    memcpy(p.container, self().container, sizeof p.container);
    p.task = slot;
    snprintf(p.path, sizeof p.path, "%s", self().path);
    p.image = self().image;  // the same image, and the descriptor on it is inherited
    memcpy(p.comm, self().comm, sizeof p.comm);
    self().forks++;
  }
  pid_t host = fork_guest();
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid, 0);
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    if (p.used && p.pid == pid) p.host_pid = host;
    shm::wake_all(&g->events);
    ILOG(kTrap, "  fork -> pid %d (host %d, task %d)", pid, host, slot);
    return trap::Sys::ok(static_cast<uint64_t>(pid), 0);
  }
  become(pslot);
  {
    shm::Hold h(g->lock);
    g->procs[pslot].host_pid = getpid();
  }
  ipc::become_task(slot);
  threads::reset_after_fork();
  g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  mapeof::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  if (ThreadHost* th = current_thread()) {
    th->host_tid = static_cast<int32_t>(gettid());
    th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
    th->reply_port = 0;
    guest_signals_on_fork(th);
  }
  trap::necp_reset(trap::NecpReset::Fork);
  return trap::Sys::ok(static_cast<uint64_t>(pid), 1);
}

// execve(path, argv, envp)
trap::Sys execve(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[0]);
  if (int e = path::resolve(gpath, true, hpath)) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
  if (int e = acl::check(hpath, -1, acl::kExecute)) return trap::Sys::fail(e);
  if (int e = loader::check_executable(gpath, g_sileo_enabled)) return trap::Sys::fail(e);
  char path_copy[1024];
  snprintf(path_copy, sizeof path_copy, "%s", gpath);
  char** argv = copy_strings(a[1]);
  const char* added[20];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[2], added, nadded);
  if (!begin_exec(argv, envp)) return trap::Sys::fail(d::EAGAIN_);
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  mapeof::reset_after_fork();
  iokit::reset_after_fork();
  note_exec();
  trap::necp_reset(trap::NecpReset::Exec);
  exec_image(path_copy, argv, envp);
}

// The identity the calling thread has assumed (settid), if any: that of the process whose
// pid is t_assumed_by. A fork's child (another pid) acts as its process again: XNU takes
// the child's credentials from the process, not from the forking thread.
static thread_local int32_t t_assumed_by;  // 0: none
static thread_local Cred t_cred;

static bool assumed() { return t_assumed_by && t_assumed_by == self().pid; }

Cred& cred() { return assumed() ? t_cred : self().cred; }

bool assumed_identity() { return assumed(); }

int assume_identity(uint32_t uid, uint32_t gid) {
  if (self().cred.euid != 0) return d::EPERM_;
  if (uid == kAuthIdNone) {
    if (!assumed()) return d::EPERM_;
    t_assumed_by = 0;
    return 0;
  }
  if (assumed()) return d::EPERM_;
  t_cred = {uid, uid, uid, gid, gid, gid};
  t_assumed_by = self().pid;
  g_fast_cred_assumed = 1;
  return 0;
}

// The Sandbox policy. Profiles are not evaluated here, so nothing is ever denied; what is
// kept is whether a process has had one applied, which programs ask about themselves
// (sandbox_check with no operation) and some insist on.
void set_sandboxed() { self().sandboxed = true; }
bool issetugid() { return self().sugid; }
void set_dyld_info(uint64_t addr, uint32_t size) {
  self().dyld_info_addr = addr;
  g_debug_info.dyld_infos = addr;
  self().dyld_info_size = size;
}
bool dyld_info_of_pid(int32_t pid, uint64_t* addr, uint32_t* size) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p || !p->dyld_info_addr) return false;
  *addr = p->dyld_info_addr;
  *size = p->dyld_info_size;
  return true;
}

bool sandboxed(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->sandboxed;
}

bool tweak_injected(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->tweak_injected;
}

void set_container(int32_t pid, const char* path) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p) return;
  if (path && path[0]) snprintf(p->container, sizeof p->container, "%s", path);
  else p->container[0] = 0;
}

void issue_container(int32_t pid, const char* path) {
  if (pid <= 0 || path[0] != '/' || strlen(path) >= sizeof(Proc::pending_container)) return;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (p) snprintf(p->pending_container, sizeof p->pending_container, "%s", path);
}

void consume_container(const char* path) {
  shm::Hold h(g->lock);
  Proc& p = self();
  if (!p.pending_container[0] || strcmp(path, p.pending_container)) return;
  snprintf(p.container, sizeof p.container, "%s", p.pending_container);
  p.pending_container[0] = 0;
}

bool container_of_pid(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || !p->container[0]) return false;
  snprintf(out, cap, "%s", p->container);
  return true;
}

// The spawn persona never changes after publication. Avoid the process lock under IPC.
uint32_t self_persona() {
  const uint32_t persona = self().persona;
  if (persona == kNoPersona && (identity::watch() || identity::tv())) return kSystemPersona;
  return persona;
}

uint32_t persona_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return kNoPersona;
  if (p->persona == kNoPersona && (identity::watch() || identity::tv())) return kSystemPersona;
  return p->persona;
}

int32_t asid() {
  int32_t v = self().asid;
  return v ? v : 100000;
}

void set_asid(int32_t id) {
  shm::Hold h(g->lock);
  self().asid = id ? id : 100000;
}

int32_t asid_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && p->asid) ? p->asid : 100000;
}

bool cred_of_pid(int32_t pid, Cred* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *out = p->cred;
  return true;
}

int host_pids(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0 && n < cap) out[n++] = p.host_pid;
  return n;
}

int guest_pids(int32_t (&out)[kMaxProcs]) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0) out[n++] = p.pid;
  return n;
}

int32_t host_pid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->host_pid : -1;
}

void record_net(bool tcp, bool send, bool loopback, uint64_t bytes, uint64_t packets) {
  if (!g) return;
  auto& t = g->transfers;
  if (loopback) {
    (send ? t.lo_sent : t.lo_received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.lo_packets_out : t.lo_packets_in).fetch_add(packets, std::memory_order_relaxed);
  } else {
    (send ? t.sent : t.received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.packets_out : t.packets_in).fetch_add(packets, std::memory_order_relaxed);
  }
  Proc& p = self();
  if (tcp) {
    __atomic_fetch_add(send ? &p.tcp_tx_bytes : &p.tcp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.tcp_tx_packets : &p.tcp_rx_packets, packets, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(send ? &p.udp_tx_bytes : &p.udp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.udp_tx_packets : &p.udp_rx_packets, packets, __ATOMIC_RELAXED);
  }
}

int snapshot_net(NetSnapshot* out, int max_out) {
  if (!g || max_out <= 0) return 0;
  shm::Hold h(g->lock);
  int n = 0;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    uint64_t trxb = __atomic_load_n(&p.tcp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t ttxb = __atomic_load_n(&p.tcp_tx_bytes, __ATOMIC_RELAXED);
    uint64_t urxb = __atomic_load_n(&p.udp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t utxb = __atomic_load_n(&p.udp_tx_bytes, __ATOMIC_RELAXED);
    if (!(trxb | ttxb | urxb | utxb)) continue;
    if (n >= max_out) break;
    auto& s = out[n++];
    s.pid = p.pid;
    s.uid = p.cred.euid;
    memcpy(s.comm, p.comm, sizeof s.comm);
    s.tcp_rx_bytes = trxb;
    s.tcp_tx_bytes = ttxb;
    s.tcp_rx_packets = __atomic_load_n(&p.tcp_rx_packets, __ATOMIC_RELAXED);
    s.tcp_tx_packets = __atomic_load_n(&p.tcp_tx_packets, __ATOMIC_RELAXED);
    s.udp_rx_bytes = urxb;
    s.udp_tx_bytes = utxb;
    s.udp_rx_packets = __atomic_load_n(&p.udp_rx_packets, __ATOMIC_RELAXED);
    s.udp_tx_packets = __atomic_load_n(&p.udp_tx_packets, __ATOMIC_RELAXED);
  }
  return n;
}

uint64_t start_abstime_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && !p->exited) ? p->start_abstime : 0;
}

trap::Sys setsid() {
  pid_t r = ::setsid();
  if (r < 0) {
    // Allow best-effort fallback only when the first guest process (pid 1) inherited host
    // process-group leadership from its launcher; real forked children get POSIX EPERM if
    // already a process group leader.
    shm::Hold h(g->lock);
    if (self().pid != 1 && self().pgid == self().pid) return trap::Sys::fail(d::EPERM_);
    self().sid = self().pid;
    self().pgid = self().pid;
    self().host_pgid = static_cast<int32_t>(::getpgrp());
    return trap::Sys::ok(static_cast<uint64_t>(self().pid));
  }
  shm::Hold h(g->lock);
  self().sid = self().pid;
  self().pgid = self().pid;
  self().host_pgid = static_cast<int32_t>(r);
  return trap::Sys::ok(static_cast<uint64_t>(self().pid));
}

trap::Sys getsid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->sid ? p->sid : kProcessGroup));
}

trap::Sys setpgid(int32_t gpid, int32_t gpgid) {
  if (gpid < 0 || gpgid < 0) return trap::Sys::fail(d::EINVAL_);
  int32_t target_gpid = gpid ? gpid : self().pid;
  int32_t target_gpgid = gpgid ? gpgid : target_gpid;
  pid_t target_hpid = -1;
  pid_t target_hpgid = -1;
  {
    shm::Hold h(g->lock);
    Proc* target = by_pid(target_gpid);
    if (!target || target->exited) return trap::Sys::fail(d::ESRCH_);
    // The first guest process can lead a session without leading its host's.
    if (target->sid == target->pid) return trap::Sys::fail(d::EPERM_);
    target_hpid = target->host_pid;
    if (target_gpgid == target_gpid) {
      target_hpgid = target->host_pid;
    } else {
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == target_gpgid && p.sid == target->sid && p.host_pgid > 0) {
          target_hpgid = p.host_pgid;
          break;
        }
      }
      if (target_hpgid <= 0) {
        Proc* leader = by_pid(target_gpgid);
        if (leader && !leader->exited && leader->sid == target->sid && leader->host_pid > 0)
          target_hpgid = leader->host_pid;
      }
      if (target_hpgid <= 0) return trap::Sys::fail(d::EPERM_);
    }
  }
  if (::setpgid(target_hpid, target_hpgid) != 0) return trap::Sys::fail(d::err(errno));
  shm::Hold h(g->lock);
  if (Proc* target = by_pid(target_gpid)) {
    target->pgid = target_gpgid;
    target->host_pgid = static_cast<int32_t>(target_hpgid);
  }
  return trap::Sys::ok();
}

trap::Sys getpgid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->pgid ? p->pgid : kProcessGroup));
}

int32_t pgid_of(int32_t gpid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  return (p && p->pgid) ? p->pgid : kProcessGroup;
}

int32_t host_pgid_of_guest(int32_t guest_pgid) {
  if (guest_pgid <= 0) return -1;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.pgid == guest_pgid && p.host_pgid > 0) return p.host_pgid;
  Proc* leader = by_pid(guest_pgid);
  if (leader && !leader->exited && leader->host_pid > 0) return leader->host_pid;
  return -1;
}

int32_t guest_pgid_of_host(int32_t host_pgid) {
  if (host_pgid <= 0) return kProcessGroup;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  for (const auto& p : g->procs)
    if (p.used && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  if (Proc* leader = by_host_pid(host_pgid)) return leader->pgid ? leader->pgid : leader->pid;
  return kProcessGroup;
}

int32_t guest_pid_of(int32_t host_pid) {
  shm::Hold h(g->lock);
  Proc* p = by_host_pid(host_pid);
  return p ? p->pid : -1;
}

int32_t guest_pid_of_signal_safe(int32_t host_pid) {
  if (!g || host_pid <= 0) return -1;
  for (int i = 0; i < kMaxProcs; ++i) {
    if (!__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE)) continue;
    if (__atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid) {
      int32_t pid = __atomic_load_n(&g->procs[i].pid, __ATOMIC_RELAXED);
      if (__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid)
        return pid;
    }
  }
  return -1;
}

bool take_child_exited() {
  return g && __atomic_exchange_n(&self().child_exited, 0, __ATOMIC_ACQ_REL) != 0;
}

void reap_auto_reaped_children() {
  int st = 0;
  for (;;) {
    pid_t r = waitpid(-1, &st, WNOHANG);
    if (r <= 0) break;
    int32_t out_pid = 0;
    int reap_task = -1;
    {
      shm::Hold h(g->lock);
      Proc* p = by_host_pid(r);
      if (p) {
        out_pid = p->pid;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          if (!p->exited) p->status = wait_status_to_darwin(st);
          mark_exited(*p);
          p->used = false;
          shm::wake_all(&g->events);
          reap_task = take_task(*p);
        }
      }
    }
    if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);
    if (WIFEXITED(st) || WIFSIGNALED(st)) {
      torch::release_process(static_cast<int32_t>(r));
      iosurface::process_gone(static_cast<int32_t>(r));
    }
  }
}

// wait4(pid, status*, options, rusage*)
trap::Sys wait4(trap::Ctx& c, const uint64_t* a) {
  const bool autoreap = guest_sigchld_autoreap();
  if (autoreap) reap_auto_reaped_children();
  int32_t gpid = static_cast<int32_t>(a[0]);
  pid_t hpid = -1;
  if (gpid > 0) {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p || p->ppid != self().pid) return trap::Sys::fail(d::ECHILD_);
    hpid = p->host_pid;
  }
  int options = static_cast<int>(a[2]) & (WNOHANG | WUNTRACED);
  for (;;) {
    int st = 0;
    pid_t r;
    do {
      r = waitpid(hpid, &st, options);
      if (r < 0 && errno == EINTR && (exec_stop_requested() || guest_signal_has_pending(c.th)))
        return trap::Sys::fail(d::EINTR_);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return trap::Sys::fail(d::err(errno));
    if (r == 0) return trap::Sys::ok(0);
    int32_t out_pid = 0;
    int reap_task = -1;
    {
      shm::Hold h(g->lock);
      Proc* p = by_host_pid(r);
      if (p) {
        out_pid = p->pid;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          if (!p->exited) p->status = wait_status_to_darwin(st);
          mark_exited(*p);
          p->used = false;
          shm::wake_all(&g->events);
          reap_task = take_task(*p);
        }
      }
    }
    if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);  // when the child could not (killed)
    if (WIFEXITED(st) || WIFSIGNALED(st)) {
      torch::release_process(static_cast<int32_t>(r));
      iosurface::process_gone(static_cast<int32_t>(r));
    }
    if (autoreap && (WIFEXITED(st) || WIFSIGNALED(st))) continue;
    int dst = wait_status_to_darwin(st);
    const uint8_t usage[144] = {};
    if ((a[1] && !trap::copy_out(a[1], &dst, 4)) || (a[3] && !trap::copy_out(a[3], usage, sizeof usage)))
      return trap::Sys::fail(d::EFAULT_);
    return trap::Sys::ok(static_cast<uint64_t>(out_pid));
  }
}

// Linux queues a private SIGKILL on the threads of a group committed to
// fatal signal delivery. A process-wide pending TERM alone proves nothing.
// If procfs is unavailable, keep waitid nonblocking and rely on the watcher.
static bool group_exiting(pid_t host) {
  char buf[2048];
  auto read_state = [&](const char* file) {
    char name[64];
    snprintf(name, sizeof name, "/proc/%d/%s", host, file);
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = 0;
    return true;
  };
  if (read_state("status")) {
    constexpr char key[] = "\nSigPnd:";
    const char* pending = strstr(buf, key);
    if (pending && (strtoull(pending + sizeof key - 1, nullptr, 16) & (1ull << (SIGKILL - 1)))) return true;
  }

  // The leader can dequeue the signal and begin do_exit before the status
  // read. A retired guest main thread parks its host leader, so PF_EXITING
  // here denotes teardown, not pthread_exit.
  if (!read_state("stat")) return false;
  const char* end = strrchr(buf, ')');
  unsigned flags = 0;
  constexpr unsigned kExiting = 0x4;  // Linux task flags, field 9 of proc_pid_stat(5).
  return end && sscanf(end + 1, " %*c %*d %*d %*d %*d %*d %u", &flags) == 1 && (flags & kExiting);
}

// kill(pid, signum, posix)
trap::Sys kill(trap::Ctx& c, const uint64_t* a) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  int sig = darwin_signal_to_linux(static_cast<int>(a[1]));
  if (gpid == -1) {
    ILOG(kMissing, "kill to all processes (-1)");
    return trap::Sys::ok();
  }
  if (gpid <= 0) {
    // Signal a guest process group: gpid == 0 targets self's group; gpid < -1 targets -gpid.
    // Deliver individually to live guest host_pids in the group so host processes are never hit.
    int32_t target_gpgid = (gpid == 0) ? self().pgid : -gpid;
    pid_t targets[kMaxProcs];
    int ntargets = 0;
    {
      shm::Hold h(g->lock);
      for (auto& p : g->procs) {
        if (!p.used || p.exited || p.pgid != target_gpgid || p.host_pid <= 0) continue;
        if (sig == SIGCONT && p.suspend_count > 0) {
          __atomic_store_n(&p.suspend_count, 0, __ATOMIC_RELEASE);
          shm::wake_all(&p.suspend_seq);
        }
        if (p.pid == self().pid && sig != 0 && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT &&
            !guest_signal_is_caught(static_cast<int>(a[1])) && !guest_signal_is_counted(static_cast<int>(a[1])))
          continue;
        targets[ntargets++] = p.host_pid;
      }
    }
    if (ntargets == 0) return trap::Sys::fail(d::ESRCH_);
    if (sig == 0) return trap::Sys::ok();
    int sent = 0;
    int last_err = 0;
    for (int i = 0; i < ntargets; ++i) {
      if (::kill(targets[i], sig) == 0) ++sent;
      else last_err = errno;
    }
    if (sent == 0 && last_err) return trap::Sys::fail(d::err(last_err));
    return trap::Sys::ok();
  }
  pid_t hpid;
  int child_slot = -1;
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p) return trap::Sys::fail(d::ESRCH_);
    hpid = p->host_pid;
    if (p->ppid == self().pid && !p->adopted) child_slot = static_cast<int>(p - g->procs);
  }
  if (sig == 0) return trap::Sys::ok();
  if (sig == SIGCONT) {
    // Also releases a child held by POSIX_SPAWN_START_SUSPENDED.
    Proc* p;
    {
      shm::Hold h(g->lock);
      p = by_pid(gpid);
    }
    if (p && p->suspend_count > 0) {
      __atomic_store_n(&p->suspend_count, 0, __ATOMIC_RELEASE);
      shm::wake_all(&p->suspend_seq);
    }
  }
  if (gpid == self().pid && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT &&
      !guest_signal_is_caught(static_cast<int>(a[1])) && !guest_signal_is_counted(static_cast<int>(a[1]))) {
    // One whose default action ends the process with a core image, left at that: it ends on it.
    crashreport::signal_to_self(static_cast<int>(a[1]), c.th ? c.th->guest_sigmask : 0, c.uc);
    ILOG(kMissing, "kill(self, %d): guest signal has no handler", static_cast<int>(a[1]));
    return trap::Sys::ok();
  }
  if (::kill(hpid, sig) != 0) return trap::Sys::fail(d::err(errno));
  // A supervisor may replace a child as soon as it handles the next
  // request. Publish an irrevocable exit in this turn, without reaping it.
  // A caught, ignored or blocked TERM must leave the sender free to run.
  if (child_slot >= 0 && (sig == SIGKILL || sig == SIGTERM)) {
    if (child_exited({child_slot, hpid, gpid, false}, sig == SIGKILL || group_exiting(hpid)))
      kevent::process_exited(gpid);
  }
  return trap::Sys::ok();
}

bool path_of(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (out && cap) snprintf(out, cap, "%s", p->path);
  return true;
}

bool image_of(int32_t pid, char* path, size_t cap, ExecImage* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (path && cap) snprintf(path, cap, "%s", p->path);
  *out = p->image;
  out->host_pid = p->host_pid;  // a fork's child holds the descriptor its parent did
  return true;
}

bool is_image_fd(int fd) { return fd >= 0 && fd == g_image_fd; }

bool is_kernel_fd(int fd) {
  return fd == kLogFd || fileport::is_endpoint(fd) || is_image_fd(fd) || kevent::backend_fd(fd);
}

int32_t ppid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->ppid : -1;
}

bool info_of_pid(int32_t pid, Info* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  memcpy(out->comm, p->comm, sizeof out->comm);
  out->ppid = p->ppid;
  out->cred = p->cred;
  out->exited = p->exited;
  return true;
}

trap::Sys getppid() { return trap::Sys::ok(static_cast<uint64_t>(self().ppid)); }

// pid_suspend and pid_resume. runningboardd resumes every app it starts this way, one that
// waits for a debugger as well: that one stays held, by POSIX_SPAWN_START_SUSPENDED.
trap::Sys suspend_resume(int32_t pid, bool suspend) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return trap::Sys::fail(d::ESRCH_);
  __atomic_store_n(&p->pid_suspended, suspend ? 1 : 0, __ATOMIC_RELEASE);
  if (!suspend) shm::wake_all(&p->suspend_seq);
  return trap::Sys::ok();
}

// task_suspend and task_resume count.
int task_suspend_resume(int task, bool suspend) {
  shm::Hold h(g->lock);
  for (auto& p : g->procs) {
    if (!p.used || p.exited || p.task != task) continue;
    if (suspend) {
      __atomic_add_fetch(&p.suspend_count, 1, __ATOMIC_RELEASE);
    } else if (p.suspend_count > 0) {
      __atomic_sub_fetch(&p.suspend_count, 1, __ATOMIC_RELEASE);
      shm::wake_all(&p.suspend_seq);
    }
    return 0;
  }
  return 4;
}

}  // namespace idroid::proc
