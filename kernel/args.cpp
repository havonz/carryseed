// SPDX-License-Identifier: GPL-3.0-or-later

// XNU reaches a caller's memory with copyin and copyout alone, so a pointer to nothing is EFAULT.
// ikernel runs in the guest's own address space and its calls use the pointers as they are: a bad
// one was a fault of ikernel's and ended the process. The pointer arguments of every BSD call are
// therefore looked at before the call is made, from the table here: what each points to, and
// whether the call reads or writes it. The prototypes are those of syscalls.master (XNU's
// interface). What a call hands to Linux as it is (read's and write's buffers, a vector's) is not
// here: Linux answers EFAULT itself. Nor is what a call copies with copy_in and copy_out.
//
// Of a buffer whose filling depends on the answer only the start is looked at: a caller may pass
// a size larger than what it has room for, and XNU only faults on what it writes.

#include "args.h"

#include <cstring>

#include "gen/trap_names.inc"
#include "signals.h"
#include "vm.h"

namespace idroid::trap {
namespace {

using namespace gen;

enum Way : uint8_t {
  kNone,
  kPath,   // a string the call reads; never null
  kIn,     // read
  kOut,    // written
  kInOut,  // both
  kValRes, // a buffer whose room is in the socklen_t that the next argument points to
  kArgv,   // an array of strings, ended by a null
  kMsgIn, kMsgOut,  // a msghdr to send, to receive
};

struct Arg {
  Way way = kNone;
  uint8_t at = 0;
  bool must = false;  // null is EFAULT too, not "none"
  uint16_t size = 0;
  int8_t times = -1;  // the argument with the count
  uint16_t most = 0;  // look at no more than this many bytes
};

struct Call {
  int num;
  Arg args[4];
};

constexpr Arg path(uint8_t at) { return {kPath, at, true}; }
constexpr Arg in(uint8_t at, uint16_t n) { return {kIn, at, false, n}; }
constexpr Arg out(uint8_t at, uint16_t n) { return {kOut, at, false, n}; }
constexpr Arg must_in(uint8_t at, uint16_t n) { return {kIn, at, true, n}; }
constexpr Arg must_out(uint8_t at, uint16_t n) { return {kOut, at, true, n}; }
constexpr Arg inout(uint8_t at, uint16_t n) { return {kInOut, at, false, n}; }
constexpr Arg in_n(uint8_t at, uint16_t n, int8_t times) { return {kIn, at, false, n, times}; }
constexpr Arg out_n(uint8_t at, uint16_t n, int8_t times, uint16_t most) { return {kOut, at, false, n, times, most}; }

constexpr uint16_t kStat = 144, kStatfs = 2168, kRusage = 144, kAttrs = 24;

constexpr Call kCalls[] = {
    {B_open, {path(0)}}, {B_open_nocancel, {path(0)}}, {B_open_dprotected_np, {path(0)}},
    {B_open_extended, {path(0)}}, {B_openat, {path(1)}}, {B_openat_nocancel, {path(1)}},
    {B_openat_dprotected_np, {path(1)}}, {B_guarded_open_np, {path(0), must_in(1, 8)}},
    {B_guarded_open_dprotected_np, {path(0), must_in(1, 8)}},
    {B_access, {path(0)}}, {B_faccessat, {path(1)}}, {B_chdir, {path(0)}}, {B___pthread_chdir, {path(0)}},
    {B_mkdir, {path(0)}}, {B_mkdir_extended, {path(0)}}, {B_mkdirat, {path(1)}}, {B_mkfifo, {path(0)}}, {B_rmdir, {path(0)}},
    {B_unlink, {path(0)}}, {B_unlinkat, {path(1)}}, {B_link, {path(0), path(1)}}, {B_linkat, {path(1), path(3)}},
    {B_symlink, {path(0), path(1)}}, {B_symlinkat, {path(0), path(2)}},
    {B_rename, {path(0), path(1)}}, {B_renameat, {path(1), path(3)}}, {B_renameatx_np, {path(1), path(3)}},
    {B_clonefileat, {path(1), path(3)}}, {B_fclonefileat, {path(2)}},
    {B_chmod, {path(0)}}, {B_chmod_extended, {path(0)}}, {B_fchmodat, {path(1)}}, {B_chflags, {path(0)}},
    {B_chown, {path(0)}}, {B_lchown, {path(0)}}, {B_fchownat, {path(1)}}, {B_truncate, {path(0)}},
    {B_pathconf, {path(0)}}, {B_utimes, {path(0), in(1, 32)}}, {B_futimes, {in(1, 32)}},
    {B_readlink, {path(0), out_n(1, 1, 2, 1)}}, {B_readlinkat, {path(1), out_n(2, 1, 3, 1)}},
    {B_stat64, {path(0), must_out(1, kStat)}}, {B_lstat64, {path(0), must_out(1, kStat)}},
    {B_fstat64, {must_out(1, kStat)}}, {B_fstatat64, {path(1), must_out(2, kStat)}},
    {B_stat64_extended, {path(0), must_out(1, kStat)}}, {B_lstat64_extended, {path(0), must_out(1, kStat)}},
    {B_fstat64_extended, {must_out(1, kStat)}},
    {B_statfs64, {path(0), must_out(1, kStatfs)}}, {B_fstatfs64, {must_out(1, kStatfs)}},
    {B_getfsstat64, {out_n(0, 1, 1, kStatfs)}},
    {B_getattrlist, {path(0), must_in(1, kAttrs), out_n(2, 1, 3, 4)}},
    {B_fgetattrlist, {must_in(1, kAttrs), out_n(2, 1, 3, 4)}},
    {B_getattrlistat, {path(1), must_in(2, kAttrs), out_n(3, 1, 4, 4)}},
    {B_getattrlistbulk, {must_in(1, kAttrs), out_n(2, 1, 3, 4)}},
    // (Their lists are read once the file is found: setattrlist copies them itself.)
    {B_setattrlist, {path(0)}}, {B_setattrlistat, {path(1)}},
    {B_getxattr, {path(0), path(1), out_n(2, 1, 3, 1)}}, {B_fgetxattr, {path(1), out_n(2, 1, 3, 1)}},
    {B_setxattr, {path(0), path(1), in_n(2, 1, 3)}}, {B_fsetxattr, {path(1), in_n(2, 1, 3)}},
    {B_listxattr, {path(0), out_n(1, 1, 2, 1)}}, {B_flistxattr, {out_n(1, 1, 2, 1)}},
    {B_removexattr, {path(0), path(1)}}, {B_fremovexattr, {path(1)}},
    {B_getdirentries64, {out_n(1, 1, 2, 8), out(3, 8)}}, {B_fsgetpath, {out_n(0, 1, 1, 1), must_in(2, 8)}},
    {B_quotactl, {path(0)}}, {B_unmount, {path(0)}},
    {B_guarded_close_np, {must_in(1, 8)}}, {B_guarded_kqueue_np, {must_in(0, 8)}},
    {B_change_fdguard_np, {in(1, 8), in(3, 8), inout(5, 4)}},
    {B_guarded_write_np, {must_in(1, 8)}}, {B_guarded_pwrite_np, {must_in(1, 8)}},
    {B_guarded_writev_np, {must_in(1, 8), in_n(2, 16, 3)}},
    {B_readv, {in_n(1, 16, 2)}}, {B_readv_nocancel, {in_n(1, 16, 2)}},
    {B_writev, {in_n(1, 16, 2)}}, {B_writev_nocancel, {in_n(1, 16, 2)}},
    {B_preadv, {in_n(1, 16, 2)}}, {B_preadv_nocancel, {in_n(1, 16, 2)}},
    {B_pwritev, {in_n(1, 16, 2)}}, {B_pwritev_nocancel, {in_n(1, 16, 2)}},
    {B_pipe2, {must_out(0, 8)}}, {B_fileport_makeport, {must_out(1, 4)}},
    {B_audit_session_port, {must_out(1, 4)}},

    {B_poll, {{kInOut, 0, false, 8, 1}}}, {B_poll_nocancel, {{kInOut, 0, false, 8, 1}}},
    {B_kevent, {in_n(1, 32, 2), out_n(3, 32, 4, 32), in(5, 16)}},
    {B_kevent64, {in_n(1, 48, 2), out_n(3, 48, 4, 48), in(6, 16)}},
    {B_kevent_qos, {in_n(1, 72, 2), out_n(3, 72, 4, 72), inout(6, 8)}},
    {B_kevent_id, {in_n(1, 72, 2), out_n(3, 72, 4, 72), inout(6, 8)}},
    {B_kqueue_workloop_ctl, {in_n(2, 1, 3)}},

    {B_bind, {in_n(1, 1, 2)}}, {B_connect, {in_n(1, 1, 2)}}, {B_connect_nocancel, {in_n(1, 1, 2)}},
    {B_connectx, {must_in(1, 40), out(6, 8), out(7, 4)}},
    {B_accept, {{kValRes, 1}}}, {B_accept_nocancel, {{kValRes, 1}}},
    {B_getsockname, {{kValRes, 1, true}}}, {B_getpeername, {{kValRes, 1, true}}},
    {B_recvfrom, {{kValRes, 4}}}, {B_recvfrom_nocancel, {{kValRes, 4}}},
    {B_sendto, {in_n(4, 1, 5)}}, {B_sendto_nocancel, {in_n(4, 1, 5)}},
    {B_getsockopt, {{kValRes, 3}}}, {B_setsockopt, {in_n(3, 1, 4)}},
    {B_sendmsg, {{kMsgIn, 1, true}}}, {B_sendmsg_nocancel, {{kMsgIn, 1, true}}},
    {B_recvmsg, {{kMsgOut, 1, true}}}, {B_recvmsg_nocancel, {{kMsgOut, 1, true}}},
    {B_socketpair, {must_out(3, 8)}},

    {B_gettimeofday, {out(0, 16), out(1, 8), out(2, 8)}},
    {B_getitimer, {must_out(1, 32)}}, {B_setitimer, {in(1, 32), out(2, 32)}},
    {B_getrusage, {must_out(1, kRusage)}}, {B_getrlimit, {must_out(1, 16)}}, {B_setrlimit, {must_in(1, 16)}},
    {B_getgroups, {out_n(1, 4, 0, 4)}}, {B_setgroups, {in_n(1, 4, 0)}}, {B_initgroups, {in_n(1, 4, 0)}},
    {B_getlogin, {out_n(0, 1, 1, 2)}}, {B_setlogin, {path(0)}}, {B_getentropy, {out_n(0, 1, 1, 256)}},
    {B_gethostuuid, {must_out(0, 16), must_in(1, 16)}}, {B_iopolicysys, {{kInOut, 1, true, 12}}},
    {B_getaudit_addr, {out_n(0, 1, 1, 48)}},

    {B_sigaction, {in(1, 24), out(2, 16)}}, {B_sigprocmask, {in(1, 4)}}, {B___pthread_sigmask, {in(1, 4)}},
    {B_sigaltstack, {in(0, 24), out(1, 24)}},

    {B_execve, {path(0), {kArgv, 1}, {kArgv, 2}}},
    {B_posix_spawn, {out(0, 4), path(1), {kArgv, 3}, {kArgv, 4}}},
    {B_proc_info, {out_n(4, 1, 5, 16)}}, {B_csops, {out_n(2, 1, 3, 4)}},
    {B_csops_audittoken, {out_n(2, 1, 3, 4), must_in(4, 32)}},
    {B_coalition_info, {must_in(1, 8), inout(3, 8)}},
    {B_sysctl, {{kIn, 0, true, 4, 1}, inout(3, 8), in_n(4, 1, 5)}},
    {B_sysctlbyname, {{kIn, 0, true, 1, 1}, inout(3, 8), in_n(4, 1, 5)}},
    {B_thread_selfcounts, {out_n(1, 1, 2, 8)}},

    {B_sem_open, {path(0)}}, {B_sem_unlink, {path(0)}}, {B_shm_open, {path(0)}}, {B_shm_unlink, {path(0)}},
};

constexpr int kNums = 600;
struct Index {
  uint8_t of[kNums] = {};  // 1 + the call's place in kCalls
};
constexpr Index make_index() {
  Index x;
  uint8_t at = 0;
  for (const Call& c : kCalls) x.of[c.num] = ++at;
  return x;
}
static_assert(sizeof kCalls / sizeof kCalls[0] < 255);
constexpr Index kIndex = make_index();

constexpr uint64_t kProbe = 4096;  // the smallest page a host has

template <int (*touch)(const void*)>
bool touch_all(uint64_t addr, size_t n) {
  if (!n) return true;
  if (!vm::range_in_guest(addr, n)) return false;
  for (uint64_t p = addr, end = addr + n; p < end; p = (p & ~(kProbe - 1)) + kProbe)
    if (touch(reinterpret_cast<const void*>(p)) < 0) return false;
  return true;
}

// A string the guest may read up to its end, or as far as any call reads one.
bool can_read_string(uint64_t addr, size_t most) {
  for (uint64_t p = addr, end = addr + most; p < end;) {
    const uint64_t next = (p & ~(kProbe - 1)) + kProbe;
    if (!can_read(p, 1)) return false;
    const size_t n = (next < end ? next : end) - p;
    if (memchr(reinterpret_cast<const void*>(p), 0, n)) return true;
    p = next;
  }
  return true;
}

bool can_read_strings(uint64_t list) {
  for (int i = 0; i < 65536; ++i, list += 8) {
    uint64_t s;
    if (!can_read(list, 8)) return false;
    memcpy(&s, reinterpret_cast<const void*>(list), 8);
    if (!s) return true;
    if (!can_read_string(s, 1 << 20)) return false;
  }
  return true;
}

// struct msghdr: name, namelen; iov, iovlen; control, controllen. A count of vectors that is no
// count is the call's to refuse.
bool message_ok(uint64_t addr, bool receive) {
  if (!can_read(addr, 48) || (receive && !can_write(addr, 48))) return false;
  struct {
    uint64_t name; uint32_t name_len, pad; uint64_t iov; int32_t iov_len; uint32_t pad2;
    uint64_t control; uint32_t control_len, flags;
  } m;
  memcpy(&m, reinterpret_cast<const void*>(addr), sizeof m);
  if (m.iov_len <= 0 || m.iov_len > 1024) return true;
  if (!can_read(m.iov, static_cast<size_t>(m.iov_len) * 16)) return false;
  if (receive)
    return (!m.name || !m.name_len || can_write(m.name, 1)) && (!m.control || !m.control_len || can_write(m.control, 1));
  return (!m.name || m.name_len > 255 || can_read(m.name, m.name_len)) &&
         (!m.control || m.control_len > (1 << 20) || can_read(m.control, m.control_len));
}

// ioctl's number says what it takes and gives, and how much of it (sys/ioccom.h).
bool ioctl_ok(const uint64_t* a) {
  const uint32_t req = static_cast<uint32_t>(a[1]);
  const size_t n = (req >> 16) & 0x1fff;
  return (!(req & 0x80000000u) || can_read(a[2], n)) && (!(req & 0x40000000u) || can_write(a[2], n));
}

bool select_ok(const uint64_t* a, bool p) {
  const int32_t nd = static_cast<int32_t>(a[0]);
  if (nd < 0) return true;  // EINVAL
  const size_t n = (static_cast<size_t>(nd < 65536 ? nd : 65536) + 31) / 32 * 4;
  for (int i = 1; i <= 3; ++i)
    if (a[i] && !can_write(a[i], n)) return false;
  return (!a[4] || can_read(a[4], 16)) && (!p || !a[5] || can_read(a[5], 4));
}

bool arg_ok(const Arg& g, const uint64_t* a) {
  const uint64_t p = a[g.at];
  if (!p) return !g.must;
  uint64_t n = g.size;
  if (g.times >= 0) {
    const uint64_t count = a[g.times];
    if (count > (1u << 20)) {
      // No count (a negative int), or one that is the call's to refuse.
      if (!g.most || count > INT64_MAX) return true;
      n = g.most;
    } else {
      n *= count;
    }
  }
  if (g.most && n > g.most) n = g.most;
  switch (g.way) {
    case kNone: return true;
    case kPath: return can_read_string(p, 1024);
    case kIn: return can_read(p, n);
    case kOut: case kInOut: return can_write(p, n);
    case kArgv: return can_read_strings(p);
    case kMsgIn: return message_ok(p, false);
    case kMsgOut: return message_ok(p, true);
    case kValRes: {
      const uint64_t len = a[g.at + 1];
      if (!can_write(len, 4)) return false;
      uint32_t room;
      memcpy(&room, reinterpret_cast<const void*>(len), 4);
      return can_write(p, room < 2 ? room : 2);
    }
  }
  return true;
}

}  // namespace

bool can_read(uint64_t addr, size_t n) { return touch_all<idroid_guest_can_read>(addr, n); }
bool can_write(uint64_t addr, size_t n) { return touch_all<idroid_guest_can_write>(addr, n); }

bool args_ok(int num, const uint64_t* a) {
  if (num < 0 || num >= kNums) return true;
  switch (num) {
    case B_ioctl: return ioctl_ok(a);
    case B_select: case B_select_nocancel: return select_ok(a, false);
    case B_pselect: case B_pselect_nocancel: return select_ok(a, true);
    // proc_setcontrol reads: a thread's name, mostly a constant.
    case B_proc_info: if (static_cast<uint32_t>(a[0]) == 5) return !a[4] || a[5] > 4096 || can_read(a[4], a[5]); break;
    // Refused before its pointer is used.
    case B_getentropy: if (a[1] > 256) return true; break;
    default: break;
  }
  const uint8_t at = kIndex.of[num];
  if (!at) return true;
  for (const Arg& g : kCalls[at - 1].args) {
    if (g.way == kNone) break;
    if (!arg_ok(g, a)) return false;
  }
  return true;
}

}  // namespace idroid::trap
