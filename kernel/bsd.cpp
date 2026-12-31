// SPDX-License-Identifier: GPL-3.0-or-later

// BSD system calls.
#include <dirent.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>
#include <vector>

#include "acl.h"
#include "bsd_lock.h"
#include "bsd_fd.h"
#include "commpage.h"
#include "crashreport.h"
#include "fileport.h"
#include "fsevents.h"
#include "hostlink.h"
#include "identity.h"
#include "iokit.h"
#include "torch.h"
#include "darwin.h"
#include "loader.h"
#include "log.h"
#include "memobj.h"
#include "nosigpipe.h"
#include "path.h"
#include "signals.h"
#include "threads.h"
#include "ipc.h"
#include "isa_compat.h"
#include "kevent.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"
#include "wifi.h"
#include "gen/trap_names.inc"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {

Sys sysctl(Ctx& c, const uint64_t* a);
Sys sysctlbyname(Ctx& c, const uint64_t* a);
Sys proc_info(Ctx& c, const uint64_t* a);
Sys proc_info_extended_id(Ctx& c, const uint64_t* a);
bool net_call(int n, const uint64_t* a, Sys* out);
int net_lo_closing(int fd);
bool net_lo_reconnect(int fd);
void net_lo_closed(int port);
bool net_route_fd(int fd);
Sys net_route_write(int fd, uint64_t buf, size_t len);
bool net_ctl_fd(int fd);
bool net_dgram_write(int fd, const iovec* iov, int count, long* r);
Sys net_ctl_write(int fd, const void* buf, size_t len);
bool net_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out);
bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out);
const char* mount_point(int32_t fsid);
bool lookup_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap);
bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out);
Sys csops(Ctx& c, const uint64_t* a);

namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
const char* gstr(uint64_t addr) { return reinterpret_cast<const char*>(addr); }

Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }


// Guest path of an open directory fd (for *at calls): the host path minus the root.
bool fd_guest_path(int fd, char* out) {
  char proc[64], host[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  size_t rl = strlen(path::root());
  if (strncmp(host, path::root(), rl) != 0) return false;
  strcpy(out, host[rl] ? host + rl : "/");
  return true;
}

// devfs disk nodes. A disk IOKit publishes has a block node (/dev/disk0s1) and a raw one
// (/dev/rdisk0s1); path::resolve leaves /dev names as they are. What the disk holds is an
// image file beside the guest root (disks/disk0s1), if there is one: a disk without an
// image exists but cannot be opened.
bool disk_node(const char* host_path, bool* raw, uint32_t* rdev, char* image) {
  if (strncmp(host_path, "/dev/", 5) != 0 || !iokit::disk_node(host_path + 5, raw, rdev)) return false;
  if (image) snprintf(image, path::kMax, "%s/../disks/%s", path::root(), host_path + 5 + (*raw ? 1 : 0));
  return true;
}

// Is host_path an open disk image? Gives the disk's device number.
bool host_path_is_disk(const char* host, uint32_t* rdev = nullptr) {
  if (!host) return false;
  char dir[path::kMax];
  // path::root() is absolute and has no trailing slash; its parent holds disks/.
  snprintf(dir, sizeof dir, "%s", path::root());
  char* slash = strrchr(dir, '/');
  if (!slash) return false;
  snprintf(slash, sizeof dir - (slash - dir), "/disks/");
  size_t dlen = strlen(dir);
  if (strncmp(host, dir, dlen) != 0) return false;
  bool raw;
  uint32_t dev = 0;
  iokit::disk_node(host + dlen, &raw, &dev);
  if (rdev) *rdev = dev;
  return true;
}

// Is fd an open disk (its image)? Gives the image's stat and the disk's device number.
bool fd_is_disk(int fd, struct stat* st, uint32_t* rdev = nullptr) {
  char proc[64], host[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  return host_path_is_disk(host, rdev) && fstat(fd, st) == 0;
}

void disk_stat(struct stat* st, bool raw, uint32_t rdev) {
  *st = {};
  st->st_mode = (raw ? S_IFCHR : S_IFBLK) | 0640;
  st->st_nlink = 1;
  st->st_gid = 5;  // operator
  st->st_ino = 0x300 + (rdev & 0xff) * 2 + raw;
  st->st_blksize = 4096;
}

// Resolves (dirfd, path) to a host path.
int at_path(int64_t dirfd, uint64_t p, bool follow, char* host_out) {
  const char* gpth = gstr(p);
  if (!gpth) return d::EFAULT_;
  if (gpth[0] == '/' || static_cast<int32_t>(dirfd) == d::AT_FDCWD_)
    return path::resolve(gpth, follow, host_out);
  char base[path::kMax];
  if (!fd_guest_path(static_cast<int>(dirfd), base)) return d::EBADF_;
  return path::resolve(gpth, follow, host_out, nullptr, base);
}

Sys open_camera(int flags, uint8_t stream) {
  if (strcmp(g_exe_path, "/usr/libexec/cameracaptured") || (flags & O_ACCMODE) != O_RDWR)
    return Sys::fail(d::EACCES_);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (snprintf(address.sun_path, sizeof(address.sun_path), "%s/../camera.sock", path::root()) >=
      static_cast<int>(sizeof(address.sun_path))) return Sys::fail(d::ENAMETOOLONG_);
  int fd = socket(AF_UNIX, SOCK_STREAM | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0), 0);
  if (fd < 0) return host(fd);
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    const int err = errno;
    close(fd);
    return Sys::fail(d::err(err));
  }
  ucred peer{};
  socklen_t peer_len = sizeof(peer);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != getuid()) {
    close(fd);
    return Sys::fail(d::EACCES_);
  }
  const ssize_t sent = send(fd, &stream, sizeof(stream), MSG_NOSIGNAL);
  if (sent != sizeof(stream)) {
    const int err = sent < 0 ? errno : EIO;
    close(fd);
    return Sys::fail(d::err(err));
  }
  if ((flags & O_NONBLOCK) && fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
    const int err = errno;
    close(fd);
    return Sys::fail(d::err(err));
  }
  return host(fd);
}

// The actuator (guest/audio): the waveform of iOS's haptics, to the app that has a motor to
// play it on. The app listens while it is on the screen, and the driver opens this each time
// iOS starts the actuator: with no app there the haptics go nowhere. Each write is one IO
// cycle of 16-bit samples, 48000 a second in one channel, taken whole or not at all.
Sys open_haptic(int flags) {
  if (strcmp(g_exe_path, "/usr/libexec/audiomxd") || (flags & O_ACCMODE) != O_WRONLY)
    return Sys::fail(d::EACCES_);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (snprintf(address.sun_path, sizeof address.sun_path, "%s/../haptic.sock", path::root()) >=
      static_cast<int>(sizeof address.sun_path))
    return Sys::fail(d::ENAMETOOLONG_);
  // Never waits, the connection included: the caller holds up the audio server.
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0), 0);
  if (fd < 0) return host(fd);
  ucred peer{};
  socklen_t peer_len = sizeof peer;
  int err = 0;
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0)
    err = errno;
  else if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != getuid())
    err = EACCES;
  if (err) {
    close(fd);
    return Sys::fail(d::err(err));
  }
  // The app leaves with the connection open, and a write to it then is EPIPE: the driver has
  // asked for that (signal(SIGPIPE, SIG_IGN)), but the guest's sigaction records nothing yet.
  signal(SIGPIPE, SIG_IGN);
  return host(fd);
}

// Only the host writes these FIFOs. Keep them outside the mounted root because
// host and guest share a Linux uid. Only the guest installer gets a read endpoint.
Sys open_installer_fifo(const char* name, int flags) {
  if (strcmp(g_exe_path, "/usr/libexec/idroid-installd") || (flags & O_ACCMODE) != O_RDONLY)
    return Sys::fail(d::EACCES_);
  char fifo[path::kMax];
  if (snprintf(fifo, sizeof fifo, "%s/../%s.fifo", path::root(), name) >= static_cast<int>(sizeof fifo))
    return Sys::fail(d::ENAMETOOLONG_);
  if (mkfifo(fifo, 0600) != 0 && errno != EEXIST) return Sys::fail(d::err(errno));
  struct stat st;
  if (lstat(fifo, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077))
    return Sys::fail(d::EACCES_);
  return host(open(fifo, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (flags & O_NONBLOCK)));
}

Sys do_open(int64_t dirfd, uint64_t p, int dflags, int mode, uint64_t security = 0,
            uint32_t uid = proc::kAuthIdNone, uint32_t gid = proc::kAuthIdNone) {
  const char* gpth = gstr(p);
  if (!gpth) return Sys::fail(d::EFAULT_);
  char host_path[path::kMax];
  bool follow = !(dflags & (d::O_NOFOLLOW_ | d::O_SYMLINK_));
  if (int e = at_path(dirfd, p, follow, host_path)) return Sys::fail(e);
  int lflags = d::open_flags_to_linux(dflags, host_path);
  // Keep O_NOFOLLOW on host open(2) for "/.nofollow/" paths so a concurrent swap of the
  // final component to a symlink after path::resolve() cannot open or truncate its target.
  if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
  if (((lflags & O_ACCMODE) != O_RDONLY || (lflags & (O_CREAT | O_TRUNC | O_APPEND))) &&
      d::is_macos_sealed_host_path(host_path)) {
    return Sys::fail(d::EROFS_);
  }
  if ((lflags & O_TRUNC) && is_log_file(-1, host_path)) {
    logf("ikernel: pid %d (%s) opens the kernel log with O_TRUNC (%s): not truncated", proc::self_pid(),
         g_exe_path, host_path);
    lflags &= ~O_TRUNC;
  }
  uint32_t want = static_cast<uint32_t>(mode) & 07777;
  bool narrow = (lflags & O_CREAT) && (want & 0600) != 0600;
  bool raw;
  uint32_t rdev;
  char image[path::kMax];
  if (disk_node(host_path, &raw, &rdev, image)) {
    int fd = open(image, (lflags & O_ACCMODE) | O_CLOEXEC);
    ILOG(kPath, "open %s (disk image %s) -> %d", host_path, image, fd);
    return fd < 0 && errno == ENOENT ? Sys::fail(d::ENXIO_) : host(fd);
  }
  if (!strcmp(host_path, "/dev/idroid-quick-actions")) return open_installer_fifo("quick-actions", lflags);
  if (!strcmp(host_path, "/dev/idroid-open-app")) return open_installer_fifo("open-app", lflags);
  // Android creates a fresh report for one confirmed check. Never open a guest-provided
  // path, create the file here, or allow later writes to follow a replacement.
  if (!strcmp(host_path, "/dev/idroid-network-report")) {
    if (strcmp(g_exe_path, "/usr/libexec/idroid-installd") || (lflags & O_ACCMODE) != O_WRONLY)
      return Sys::fail(d::EACCES_);
    char file[path::kMax];
    if (snprintf(file, sizeof file, "%s/../network-check.report", path::root()) >= static_cast<int>(sizeof file))
      return Sys::fail(d::ENAMETOOLONG_);
    int fd = open(file, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return host(fd);
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        st.st_nlink != 1 || st.st_size != 0) {
      close(fd);
      return Sys::fail(d::EACCES_);
    }
    return host(fd);
  }
  if (!strcmp(host_path, "/dev/idroid-camera-stream")) return open_camera(lflags, 5);
  if (!strcmp(host_path, "/dev/idroid-camera-front-stream")) return open_camera(lflags, 7);
  if (!strcmp(host_path, "/dev/idroid-camera-ultrawide-stream")) return open_camera(lflags, 6);
  if (!strcmp(host_path, "/dev/idroid-haptic")) return open_haptic(lflags);
  if (!strcmp(host_path, hostlink::kAudioDevice)) {
    // The speaker is the audio server's alone: the volume link's owner is whoever holds it,
    // so nothing else may hold it first. On macOS 15+, CoreAudio hosts third-party HAL plug-ins
    // out-of-process in com.apple.audio.Core-Audio-Driver-Service.helper.
    static constexpr const char* kMacDriverHelper =
        "/System/Library/Frameworks/CoreAudio.framework/Versions/A/XPCServices/"
        "com.apple.audio.Core-Audio-Driver-Service.helper.xpc/Contents/MacOS/"
        "com.apple.audio.Core-Audio-Driver-Service.helper";
    bool allowed = identity::mac()
                       ? (!strcmp(g_exe_path, "/usr/sbin/coreaudiod") || !strcmp(g_exe_path, kMacDriverHelper))
                       : !strcmp(g_exe_path, "/usr/libexec/audiomxd");
    if (!allowed) return Sys::fail(d::EPERM_);
    return host(hostlink::audio_open(lflags & O_CLOEXEC));
  }
  if (!strcmp(host_path, hostlink::kVolumeDevice)) return host(hostlink::volume_open(lflags & O_CLOEXEC));
  if (!strcmp(host_path, "/dev/fsevents")) return host(open("/dev/null", O_RDONLY | (lflags & O_CLOEXEC)));
  if (!strcmp(host_path, torch::kDevice))
    return host(torch::open_device(lflags & O_ACCMODE, (lflags & O_CLOEXEC) != 0,
                                   (lflags & O_NONBLOCK) != 0));
  // Never apply initial metadata to an existing file. A successful
  // exclusive create identifies the creator even when two opens race.
  int fd = -1;
  if ((lflags & O_CREAT) && !(lflags & O_PATH)) {
    acl::FileSec initial;
    if (security) {
      if (int e = acl::copy_in(initial, security)) return Sys::fail(e);
    }
    if (access(host_path, F_OK) != 0) {
      if (errno != ENOENT) return Sys::fail(d::err(errno));
      if (int e = acl::initial_owner(uid, gid)) return Sys::fail(e);
      if (int e = acl::check_parent(host_path, acl::kWrite)) return Sys::fail(e);
      fd = open(host_path, lflags | O_EXCL, narrow ? (want | 0600) : want);
      if (fd < 0 && errno != EEXIST) return Sys::fail(d::err(errno));
    }
    if (fd < 0 && (lflags & O_EXCL)) return Sys::fail(d::EEXIST_);
    if (fd >= 0) {
      int e = narrow ? d::set_guest_mode(nullptr, fd, want) : 0;
      if (!e) e = d::set_owner(host_path, fd, uid, gid, true, true);
      if (!e) e = acl::inherit(host_path, fd, false, security ? &initial : nullptr);
      if (e) {
        struct stat created, current;
        if (!fstat(fd, &created) && !lstat(host_path, &current) &&
            current.st_dev == created.st_dev && current.st_ino == created.st_ino) unlink(host_path);
        close(fd);
        return Sys::fail(e);
      }
    }
  }
  if (fd < 0) {
    if (!(lflags & O_PATH) && !(dflags & d::O_EVTONLY_)) {
      uint32_t required = (lflags & O_ACCMODE) == O_WRONLY ? 0 : acl::kRead;
      if ((lflags & O_ACCMODE) != O_RDONLY) required |= (lflags & O_APPEND) ? acl::kAppend : acl::kWrite;
      if (lflags & O_TRUNC) required |= acl::kWrite;
      if (int e = acl::check(host_path, -1, required, follow)) return Sys::fail(e);
    }
    fd = open(host_path, lflags & ~O_CREAT);
  }
  ILOG(kPath, "open %s -> %d", host_path, fd);
  return host(fd);
}

// Checks access against the guest's virtualized owner and mode (set_guest_mode widens host
// owner bits while keeping the narrower guest mode in an xattr). Returns 0 or a Darwin errno.
int access_guest(const char* host_path, int mode, bool use_effective) {
  struct stat st;
  if (stat(host_path, &st) != 0) return d::err(errno);
  if (mode == F_OK) return 0;
  if (access(host_path, mode) != 0) {
    int e = d::err(errno);
    if (e != d::EACCES_) return e;
  }
  d::apply_guest_mode(st, host_path, -1, true);
  acl::FileSec fs;
  if (int e = acl::read(fs, host_path, -1)) return e;
  const auto rights = acl::rights(fs, st, use_effective);
  if ((mode & R_OK) && !(rights & acl::kRead)) return d::EACCES_;
  if ((mode & W_OK) && !(rights & acl::kWrite)) return d::EACCES_;
  if ((mode & X_OK) && !(rights & acl::kExecute)) return d::EACCES_;
  return 0;
}

Sys do_stat(const char* host_path, bool follow, uint64_t out) {
  struct stat st;
  int r = follow ? stat(host_path, &st) : lstat(host_path, &st);
  bool raw;
  uint32_t rdev;
  if (r != 0 && errno == ENOENT && disk_node(host_path, &raw, &rdev, nullptr)) {
    disk_stat(&st, raw, rdev);
    d::stat_from_linux(st, gp<d::stat64_>(out));
    gp<d::stat64_>(out)->rdev = static_cast<int32_t>(rdev);  // Darwin's already (iokit)
    return Sys::ok();
  }
  if (r != 0 && errno == ENOENT && !strcmp(host_path, torch::kDevice)) {
    memset(&st, 0, sizeof st);
    st.st_mode = S_IFCHR | 0666;
    st.st_nlink = 1;
    st.st_ino = 0x3fe;
    st.st_rdev = 0x0f01;
    st.st_blksize = 4096;
    d::stat_from_linux(st, gp<d::stat64_>(out));
    return Sys::ok();
  }
  if (r != 0) return Sys::fail(d::err(errno));
  d::apply_guest_mode(st, host_path, -1, follow);
  d::stat_from_linux(st, gp<d::stat64_>(out));
  gp<d::stat64_>(out)->flags = d::get_guest_flags(host_path, -1, follow);
  if (int32_t dev = volume_dev(host_path); dev >= 0) gp<d::stat64_>(out)->dev = dev;
  return Sys::ok();
}

int linux_prot(uint64_t p) { return static_cast<int>(p & 7); }

Sys do_mmap(const uint64_t* a) {
  uint64_t addr = a[0], len = vm::round_up(a[1]);
  int prot = linux_prot(a[2]);
  int flags = static_cast<int>(a[3]);
  int fd = static_cast<int>(a[4]);
  int64_t off = static_cast<int64_t>(a[5]);
  if (len == 0) return Sys::fail(d::EINVAL_);
  bool anon = flags & d::MAP_ANON_;
  if (flags & d::MAP_FIXED_) {
    if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
    vm::note_ro_cache_write(addr, len);
  } else if (!(addr && !(addr & (vm::kPage - 1)) && vm::claim(addr, len))) {
    bool heap = anon && vm::is_heap_tag(static_cast<uint32_t>(fd) >> 24);
    addr = vm::allocate(len, heap ? vm::kHeapRangeLo : (addr ? addr : vm::kAllocHint));
    if (!addr) return Sys::fail(d::ENOMEM_);
  }
  // JavaScriptCore remaps MAP_JIT pages into a writable alias. A private
  // executable mapping would be copied by remap, leaving the code view empty.
  bool shared = (flags & d::MAP_SHARED_) || (anon && (flags & d::MAP_JIT_));
  int lflags = MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE);
  if (anon) lflags |= MAP_ANONYMOUS;
  // Only large sparse anonymous reservations (e.g. WebKit's 128 GiB Gigacage) need
  // MAP_NORESERVE to bypass Linux overcommit; setting it on small stacks/heaps lets
  // mprotect(PROT_NONE) guard pages merge their anon_vma into reserve_all()'s giant
  // PROT_NONE|MAP_NORESERVE VMA, which slows down fork().
  if ((flags & d::MAP_NORESERVE_) || (anon && !shared && len >= (256ull << 20))) lflags |= MAP_NORESERVE;
  memobj::on_unmap(addr, len);
  // Code dyld maps from a file (an app's own frameworks and dylibs: everything not in the shared
  // cache or the executable, which the loader rewrites) gets the loader's rewrite too: its inline
  // TSD accesses (`mrs xN, tpidrro_el0`) read the guest thread pointer from x18, as the host's
  // TPIDRRO_EL0 is 0. Unity's UnityFramework wrote its TSD slot through it at start (Sneaky
  // Sasquatch: SIGSEGV at 0x860). Mapped writable for the rewrite, which copies only the pages it
  // changes, then given the asked protection; only the file's own bytes are scanned.
  const bool code = !anon && !(flags & d::MAP_SHARED_) && (prot & PROT_EXEC);
  void* r = mmap(reinterpret_cast<void*>(addr), len, code ? prot | PROT_WRITE : prot, lflags,
                 anon ? -1 : fd, anon ? 0 : off);
  if (r == MAP_FAILED) {
    int e = errno;
    if (!(flags & d::MAP_FIXED_)) vm::release(addr, len);
    return Sys::fail(d::err(e));
  }
  struct stat st;
  const bool have_st = !anon && fstat(fd, &st) == 0;
  if (have_st && !shared && S_ISREG(st.st_mode) && st.st_size > off) {
    // The page the file ends in reads as zeros past the end, on a phone: its pages are 16 KiB.
    // The Linux pages here are 4 KiB, and the ones of that page wholly past the end would raise
    // SIGBUS (an image decoder reading a little past an ASTC file took SpringBoard down so); they
    // are given zero pages. Pages past the one the file ends in fault, as on a phone. In a shared
    // mapping they get theirs as they are touched, and lose them as the file grows (mapeof.h).
    const uint64_t in_file = static_cast<uint64_t>(st.st_size - off);
    const uint64_t host_page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    const uint64_t from = (in_file + host_page - 1) & ~(host_page - 1);
    uint64_t to = vm::round_up(in_file);
    if (to > len) to = len;
    if (from < to)
      mmap(reinterpret_cast<void*>(addr + from), to - from, code ? prot | PROT_WRITE : prot,
           MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (code) {
    if (have_st && st.st_size > off) {
      uint64_t in_file = static_cast<uint64_t>(st.st_size - off);
      const uint64_t bytes = (in_file < len ? in_file : len) & ~3ull;
      vm::mark(addr, len, true);
      loader::rewrite_tpidrro(addr, bytes);
      if (prot == (PROT_READ | PROT_EXEC)) isa_compat::note_image(addr, bytes);
    }
    mprotect(r, len, prot);
  }
  vm::mark(addr, len, true);
  ILOG(kVm, "mmap %#llx+%#llx prot %d flags %#x fd %d off %#llx", (unsigned long long)addr,
       (unsigned long long)len, prot, flags, fd, (unsigned long long)off);
  return Sys::ok(addr);
}

// Darwin rlimit resource numbers -> Linux.
int rlimit_resource(uint64_t r) {
  switch (r & 0xFFF) {
    case 0: return RLIMIT_CPU;
    case 1: return RLIMIT_FSIZE;
    case 2: return RLIMIT_DATA;
    case 3: return RLIMIT_STACK;
    case 4: return RLIMIT_CORE;
    case 5: return RLIMIT_AS;
    case 6: return RLIMIT_MEMLOCK;
    case 7: return RLIMIT_NPROC;
    case 8: return RLIMIT_NOFILE;
    default: return -1;
  }
}

int fcntl_flags_from_linux(int l) {
  int r = l & 3;
  if (l & O_NONBLOCK) r |= d::O_NONBLOCK_;
  if (l & O_APPEND) r |= d::O_APPEND_;
  return r;
}

Sys duplicated(int from, int to, bool clofork = false) {
  if (to >= 0) {
    kevent::fd_duplicated(from, to);
    necp_duplicated(from, to, clofork);
  }
  return host(to);
}

Sys do_fcntl(const uint64_t* a) {
  int fd = static_cast<int>(a[0]);
  int cmd = static_cast<int>(a[1]);
  uint64_t arg = a[2];
  switch (cmd) {
    case 0: return duplicated(fd, fcntl(fd, F_DUPFD, static_cast<int>(arg)));
    case 67: return duplicated(fd, fcntl(fd, F_DUPFD_CLOEXEC, static_cast<int>(arg)));
    case 1: {
      int flags = fcntl(fd, F_GETFD);
      return flags < 0 ? host(flags) : Sys::ok(flags | necp_clofork(fd));
    }
    case 2: {
      int r = fcntl(fd, F_SETFD, static_cast<int>(arg));
      if (!r) necp_clofork(fd, static_cast<int>(arg & 2));
      return host(r);
    }
    case 3: {
      if (int flags = kevent::queue_flags(fd); flags >= 0) return Sys::ok(flags);
      int r = fcntl(fd, F_GETFL);
      return r < 0 ? host(r) : Sys::ok(fcntl_flags_from_linux(r));
    }
    case 4: {
      if (kevent::queue_flags(fd, static_cast<int>(arg), d::O_NONBLOCK_ | d::O_APPEND_) >= 0)
        return Sys::fail(d::ENOTTY_);
      int cur = fcntl(fd, F_GETFL);
      if (cur < 0) return host(cur);
      int next = d::open_flags_to_linux(static_cast<int>(arg)) & (O_NONBLOCK | O_APPEND);
      // Preserve Linux's O_DIRECT packet-mode flag on pipes (e.g. /dev/idroid-torch one-way opens).
      if (cur & O_DIRECT) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) next |= O_DIRECT;
      }
      return host(fcntl(fd, F_SETFL, next));
    }
    case 50:    // F_GETPATH
    case 102: { // F_GETPATH_NOFIRMLINK
      char guest[path::kMax];
      if (!fd_guest_path(fd, guest)) return Sys::fail(d::EBADF_);
      size_t len = strnlen(guest, 1023);
      guest[len] = '\0';
      return copy_out(arg, guest, len + 1) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 42: {  // F_PREALLOCATE (fstore_t: flags, posmode, offset, length, bytesalloc out)
      // Space for a regular file opened for writing, from its physical end (F_PEOFPOSMODE, the
      // only mode APFS takes), the size left as it is: Linux's fallocate KEEP_SIZE. A file
      // system that cannot (EOPNOTSUPP) is answered as one that did: it is a hint.
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      int fl = fcntl(fd, F_GETFL);
      if (!S_ISREG(st.st_mode) || (fl & O_ACCMODE) == O_RDONLY) return Sys::fail(d::EBADF_);
      if (!arg || !vm::range_in_guest(arg, 32)) return Sys::fail(d::EFAULT_);
      uint8_t* fs = gp<uint8_t>(arg);
      int32_t posmode;
      int64_t off, len, got = 0;
      memcpy(&posmode, fs + 4, 4);
      memcpy(&off, fs + 8, 8);
      memcpy(&len, fs + 16, 8);
      memcpy(fs + 24, &got, 8);
      if (posmode != 3 || len < 0) return Sys::fail(d::EINVAL_);
      if (!len) return Sys::ok();
      int64_t base = static_cast<int64_t>(st.st_blocks) * 512;
      if (base < st.st_size) base = st.st_size;
      if (fallocate(fd, FALLOC_FL_KEEP_SIZE, base + off, len) != 0 && errno != EOPNOTSUPP)
        return Sys::fail(d::err(errno));
      got = len;
      memcpy(fs + 24, &got, 8);
      return Sys::ok();
    }
    case 76: {  // F_SINGLE_WRITER: a hint, taken on a file of the file system
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) return Sys::fail(d::EBADF_);
      return Sys::ok();
    }
    case 48:   // F_NOCACHE
    case 44:   // F_RDADVISE
    case 45:   // F_RDAHEAD
    case 51:   // F_FULLFSYNC
    case 85:   // F_BARRIERFSYNC
    case 101:  // F_SPECULATIVE_READ
      return Sys::ok();
    case 59:   // F_ADDSIGS
    case 61:   // F_ADDFILESIGS
    case 97:   // F_ADDFILESIGS_RETURN (dyld: code signature registered; nothing to check)
    case 98:   // F_CHECK_LV
    case 83:   // F_ADDFILESIGS_FOR_DYLD_SIM
    case 104:  // F_ADDFILESUPPL
      if (cmd == 97 && arg) {
        // fsignatures_t.fs_file_start <- end of the signed range: say the whole file
        struct stat st;
        if (fstat(fd, &st) == 0) memcpy(gp<uint8_t>(arg), &st.st_size, 8);
      }
      return Sys::ok();
    case 7: case 8: case 9:      // F_GETLK, F_SETLK, F_SETLKW
    case 10: case 93:            // F_SETLKWTIMEOUT, F_OFD_SETLKWTIMEOUT
    case 90: case 91: case 92:    // F_OFD_SETLK, F_OFD_SETLKW, F_OFD_GETLK
    case 66:   // F_GETLKPID (SDK sys/fcntl.h)
    case 94:   // F_OFD_GETLKPID (XNU sys/fcntl_private.h)
      return do_fcntl_lock(fd, cmd, arg);
    case 84:   // F_RECYCLE (XNU sys/fcntl_private.h): vnode recycling is privileged.
      if (fcntl(fd, F_GETFD) < 0) return Sys::fail(d::err(errno));
      return Sys::fail(d::EPERM_);
    case 73:   // F_SETNOSIGPIPE
      return host(nosigpipe::set(fd, static_cast<int>(arg) != 0));
    case 74:   // F_GETNOSIGPIPE
      return host(nosigpipe::get(fd));
    case 95:   // F_SETCONFINED: the fd stays in this process (no effect here)
      return Sys::ok();
    case 96:   // F_GETCONFINED
      return Sys::ok(0);
    case 63:   // F_GETPROTECTIONCLASS
      return Sys::ok(4);  // NSFileProtectionNone... class D
    case 64:   // F_SETPROTECTIONCLASS
      return Sys::ok();
    case 53:   // F_FREEZE_FS: writes to the file system wait until F_THAW_FS (a live fsck
    case 54:   // reads the disk meanwhile). Nothing writes to a disk's image, so nothing waits.
      return Sys::ok();
    default:
      ILOG(kMissing, "fcntl cmd %d", cmd);
      return Sys::fail(d::EINVAL_);
  }
}

// Translate between Linux struct termios and Darwin 64-bit struct termios (72 bytes:
// four uint64_t flag words, uint8_t c_cc[20], 4-byte pad, two uint64_t baud rates).
struct DarwinTermios {
  uint64_t iflag;
  uint64_t oflag;
  uint64_t cflag;
  uint64_t lflag;
  uint8_t cc[20];
  uint8_t pad[4];
  uint64_t ispeed;
  uint64_t ospeed;
};
static_assert(sizeof(DarwinTermios) == 72);

struct FlagMap { uint64_t darwin; tcflag_t linux_f; };
constexpr FlagMap kTermIflags[] = {
  {0x00000001u, IGNBRK},  {0x00000002u, BRKINT},  {0x00000004u, IGNPAR},
  {0x00000008u, PARMRK},  {0x00000010u, INPCK},   {0x00000020u, ISTRIP},
  {0x00000040u, INLCR},   {0x00000080u, IGNCR},   {0x00000100u, ICRNL},
  {0x00000200u, IXON},    {0x00000400u, IXOFF},   {0x00000800u, IXANY},
  {0x00002000u, IMAXBEL}, {0x00004000u, IUTF8},
};
constexpr FlagMap kTermOflags[] = {
  {0x00000001u, OPOST},  {0x00000002u, ONLCR},  {0x00000004u, XTABS},
  {0x00000020u, ONOCR},  {0x00000040u, ONLRET},
};
constexpr FlagMap kTermCflags[] = {
  {0x00000400u, CSTOPB}, {0x00000800u, CREAD},  {0x00001000u, PARENB},
  {0x00002000u, PARODD}, {0x00004000u, HUPCL},  {0x00008000u, CLOCAL},
  {0x00030000u, CRTSCTS},
};
constexpr FlagMap kTermLflags[] = {
  {0x00000001u, ECHOKE}, {0x00000002u, ECHOE},  {0x00000004u, ECHOK},
  {0x00000008u, ECHO},   {0x00000010u, ECHONL}, {0x00000020u, ECHOPRT},
  {0x00000040u, ECHOCTL},{0x00000080u, ISIG},   {0x00000100u, ICANON},
  {0x00000400u, IEXTEN}, {0x00000800u, EXTPROC},{0x00400000u, TOSTOP},
  {0x00800000u, FLUSHO}, {0x20000000u, PENDIN}, {0x80000000u, NOFLSH},
};
struct CcMap { uint8_t darwin_idx; uint8_t linux_idx; bool raw; };
constexpr CcMap kTermCc[] = {
  {0, VEOF, false},     {1, VEOL, false},     {2, VEOL2, false},
  {3, VERASE, false},   {4, VWERASE, false},  {5, VKILL, false},
  {6, VREPRINT, false}, {8, VINTR, false},    {9, VQUIT, false},
  {10, VSUSP, false},   {12, VSTART, false},  {13, VSTOP, false},
  {14, VLNEXT, false},  {15, VDISCARD, false},{16, VMIN, true},
  {17, VTIME, true},
};
struct BaudMap { speed_t linux_b; uint64_t rate; };
constexpr BaudMap kTermBauds[] = {
  {B0, 0}, {B50, 50}, {B75, 75}, {B110, 110}, {B134, 134}, {B150, 150}, {B200, 200},
  {B300, 300}, {B600, 600}, {B1200, 1200}, {B1800, 1800}, {B2400, 2400}, {B4800, 4800},
  {B9600, 9600}, {B19200, 19200}, {B38400, 38400}, {B57600, 57600}, {B115200, 115200},
  {B230400, 230400},
};

uint64_t baud_to_darwin(speed_t b) {
  for (const auto& m : kTermBauds) if (m.linux_b == b) return m.rate;
  return 38400;
}

speed_t baud_to_linux(uint64_t rate) {
  for (const auto& m : kTermBauds) if (m.rate == rate) return m.linux_b;
  return B38400;
}

void termios_to_darwin(const struct termios& lt, DarwinTermios* dt) {
  *dt = {};
  for (const auto& m : kTermIflags) if (lt.c_iflag & m.linux_f) dt->iflag |= m.darwin;
  for (const auto& m : kTermOflags) if ((lt.c_oflag & m.linux_f) == m.linux_f) dt->oflag |= m.darwin;
  switch (lt.c_cflag & CSIZE) {
    case CS5: dt->cflag |= 0x000u; break;
    case CS6: dt->cflag |= 0x100u; break;
    case CS7: dt->cflag |= 0x200u; break;
    default:  dt->cflag |= 0x300u; break;
  }
  for (const auto& m : kTermCflags) if (lt.c_cflag & m.linux_f) dt->cflag |= m.darwin;
  for (const auto& m : kTermLflags) if (lt.c_lflag & m.linux_f) dt->lflag |= m.darwin;
  memset(dt->cc, 0xff, sizeof dt->cc);  // Darwin _POSIX_VDISABLE
  for (const auto& m : kTermCc) {
    uint8_t v = lt.c_cc[m.linux_idx];
    dt->cc[m.darwin_idx] = (!m.raw && v == 0) ? 0xffu : v;
  }
  dt->ispeed = baud_to_darwin(cfgetispeed(&lt));
  dt->ospeed = baud_to_darwin(cfgetospeed(&lt));
}

void termios_to_linux(const DarwinTermios& dt, struct termios* lt) {
  tcflag_t imask = 0, omask = 0, cmask = CSIZE, lmask = 0;
  for (const auto& m : kTermIflags) imask |= m.linux_f;
  for (const auto& m : kTermOflags) omask |= m.linux_f;
  for (const auto& m : kTermCflags) cmask |= m.linux_f;
  for (const auto& m : kTermLflags) lmask |= m.linux_f;
  lt->c_iflag &= ~imask;
  lt->c_oflag &= ~omask;
  lt->c_cflag &= ~cmask;
  lt->c_lflag &= ~lmask;
  for (const auto& m : kTermIflags) if (dt.iflag & m.darwin) lt->c_iflag |= m.linux_f;
  for (const auto& m : kTermOflags) if (dt.oflag & m.darwin) lt->c_oflag |= m.linux_f;
  switch (dt.cflag & 0x300u) {
    case 0x000u: lt->c_cflag |= CS5; break;
    case 0x100u: lt->c_cflag |= CS6; break;
    case 0x200u: lt->c_cflag |= CS7; break;
    default:     lt->c_cflag |= CS8; break;
  }
  for (const auto& m : kTermCflags) if (dt.cflag & m.darwin) lt->c_cflag |= m.linux_f;
  for (const auto& m : kTermLflags) if (dt.lflag & m.darwin) lt->c_lflag |= m.linux_f;
  for (const auto& m : kTermCc) {
    uint8_t v = dt.cc[m.darwin_idx];
    lt->c_cc[m.linux_idx] = (!m.raw && v == 0xffu) ? 0u : v;
  }
  cfsetispeed(lt, baud_to_linux(dt.ispeed));
  cfsetospeed(lt, baud_to_linux(dt.ospeed));
}

Sys do_ioctl_termios(int fd, uint32_t req, uint64_t arg) {
  if (!arg || !vm::range_in_guest(arg, sizeof(DarwinTermios))) return Sys::fail(d::EFAULT_);
  struct termios lt{};
  if (tcgetattr(fd, &lt) != 0) return Sys::fail(d::err(errno));
  if (req == 0x40487413u) {  // TIOCGETA
    DarwinTermios dt;
    termios_to_darwin(lt, &dt);
    memcpy(gp<void>(arg), &dt, sizeof dt);
    return Sys::ok();
  }
  DarwinTermios dt;
  memcpy(&dt, gp<const void>(arg), sizeof dt);
  termios_to_linux(dt, &lt);
  int act = req == 0x80487415u ? TCSADRAIN : req == 0x80487416u ? TCSAFLUSH : TCSANOW;
  return tcsetattr(fd, act, &lt) == 0 ? Sys::ok() : Sys::fail(d::err(errno));
}

// TIOCGETD and TIOCSETD: Darwin's TTYDISC (0) is Linux's N_TTY, the only line
// discipline a host pty has. stty asks for it before changing terminal modes.
Sys do_ioctl_ldisc(int fd, uint32_t req, uint64_t arg) {
  if (!arg || !vm::range_in_guest(arg, 4)) return Sys::fail(d::EFAULT_);
  struct termios lt{};
  if (tcgetattr(fd, &lt) != 0) return Sys::fail(d::err(errno));
  if (req == 0x4004741au) {  // TIOCGETD
    int32_t ldisc = 0;       // TTYDISC
    return copy_out(arg, &ldisc, sizeof ldisc) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }
  int32_t ldisc = 0;
  if (!copy_in(&ldisc, arg, sizeof ldisc)) return Sys::fail(d::EFAULT_);
  return ldisc == 0 ? Sys::ok() : Sys::fail(d::ENXIO_);
}

Sys do_getdirentries64(const uint64_t* a) {
  int64_t base = 0;
  int e = 0;
  int64_t n = bsd_fd::getdirentries64(static_cast<int>(a[0]), gp<uint8_t>(a[1]), a[2],
                                     a[3] ? &base : nullptr, &e);
  if (n < 0) return Sys::fail(e);
  if (a[3]) memcpy(gp<uint8_t>(a[3]), &base, 8);
  return Sys::ok(static_cast<uint64_t>(n));
}

// ulock: the low byte of op is the type (XNU: 1 COMPARE_AND_WAIT, 2 UNFAIR_LOCK,
// 3 COMPARE_AND_WAIT_SHARED, 4 UNFAIR_LOCK64_SHARED, 5 COMPARE_AND_WAIT64,
// 6 COMPARE_AND_WAIT64_SHARED); ULF_* flags above it. With ULF_NO_ERRNO (0x01000000) an
// error is the negative return value, not errno.
bool ulock_shared(uint32_t type) { return type == 3 || type == 4 || type == 6; }
bool ulock_64(uint32_t type) { return type == 4 || type == 5 || type == 6; }

Sys ulock_result(uint32_t op, int err, uint64_t value = 0) {
  if (!err) return Sys::ok(value);
  if (op & 0x01000000u) return Sys::ok(static_cast<uint64_t>(-static_cast<int64_t>(err)));
  return Sys::fail(err);
}

// psynch condition variables (pthread condvars over non-ulock mutexes). The userspace
// side keeps the L/S/U sequence words; an ordinary signaller advances U before calling in. A
// waiter sleeps on U (a shared futex: process-shared condvars live in shared memory)
// for the value it saw, so a signal that came first is never lost, and returns EINTR:
// libpthread treats that as a wakeup and settles S itself (one waiter fewer).
uint32_t* cv_useq(uint64_t cv) {
  uint32_t bits;
  memcpy(&bits, reinterpret_cast<void*>(cv + 12), 4);
  bool misalign = (bits >> 29) & 1;
  return reinterpret_cast<uint32_t*>(cv + (misalign ? 24 : 32));
}

Sys psynch_mutexdrop(uint64_t m);

Sys psynch_cvwait(const uint64_t* a) {
  // (cv, cvlsgen, cvugen, mutex, mugen, flags, sec, nsec)
  uint32_t* u = cv_useq(a[0]);
  uint32_t seen = static_cast<uint32_t>(a[2]);
  int64_t sec = static_cast<int64_t>(a[6]);
  int32_t nsec = static_cast<int32_t>(a[7]);
  struct timespec ts{static_cast<time_t>(sec), nsec}, *tp = (sec || nsec) ? &ts : nullptr;
  // A mutex passed in had waiters when libpthread released it: the kernel hands it on
  // (XNU's mutexdrop) before the waiter sleeps.
  if (a[3]) psynch_mutexdrop(a[3]);
  long r = syscall(SYS_futex, u, FUTEX_WAIT, seen, tp, nullptr, 0);
  if (r != 0 && errno == ETIMEDOUT) return Sys::fail(d::ETIMEDOUT_);
  return Sys::fail(d::EINTR_);
}

Sys psynch_cvwake(uint64_t cv, bool all) {
  syscall(SYS_futex, cv_useq(cv), FUTEX_WAKE, all ? INT32_MAX : 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

Sys psynch_cvsignal(const uint64_t* a) {
  if (!a[3]) return psynch_cvwake(a[0], false);

  // We deliver directed signals as broadcasts. Unlike pthread_cond_broadcast,
  // pthread_cond_signal_thread_np does not advance U before entering the kernel.
  // Publish the signaller's L before waking: a waiter may have released its
  // mutex and sampled U without having reached FUTEX_WAIT yet.
  if (!vm::range_in_guest(a[0], 48)) return Sys::fail(d::EFAULT_);
  uint32_t bits = 0;
  iovec local{&bits, sizeof bits}, remote{reinterpret_cast<void*>(a[0] + 12), sizeof bits};
  if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != sizeof bits) return Sys::fail(d::EFAULT_);
  uint64_t u_addr = a[0] + (((bits >> 29) & 1) ? 24 : 32);
  if ((u_addr & 3) || !vm::range_in_guest(u_addr, 4)) return Sys::fail(d::EFAULT_);
  uint32_t* u = reinterpret_cast<uint32_t*>(u_addr);

  uint32_t seen = static_cast<uint32_t>(a[2]);
  uint32_t limit = static_cast<uint32_t>(a[1]) & ~0xffu;
  for (int faults = 0; static_cast<int32_t>(limit - seen) > 0;) {
    int r = idroid_guest_cas32(u, &seen, limit);
    if (r > 0) break;
    if (r < 0) {
      // Retry briefly in case another thread concurrently restored a CoW snapshot page
      // right before our fault reached memobj::on_write_fault().
      if (++faults >= 3) return Sys::fail(d::EFAULT_);
      sched_yield();
    }
  }
  syscall(SYS_futex, u, FUTEX_WAKE, INT32_MAX, nullptr, nullptr, 0);
  return Sys::ok(0);
}

// psynch mutexes (fairshare and firstfit policies, chosen per mutex). The userspace side
// keeps the sequence words; the kernel only parks lockers and hands the lock on. Here a
// mutex's handoffs are counted (a drop that comes before its waiter is not lost): a
// waiter takes one and returns, and libpthread then takes the lock or, if another
// thread got it first (firstfit), waits again.
// Retire idle mutexes as in tiann/iDroid #5263. Keep the backing storage fixed:
// the trap path does not allocate, and a delayed futex wake can only prompt a
// new waiter to recheck its count. The limit applies to live mutexes only.
struct MutexGrant {
  uint64_t addr;
  uint32_t waiters;
  std::atomic<uint32_t> grants;
  MutexGrant* next;
};
constexpr unsigned kMutexSlots = 4096;
MutexGrant g_mutex_grants[kMutexSlots];
MutexGrant* g_mutex_heads[256];
MutexGrant* g_mutex_free;
unsigned g_mutex_count;
std::atomic_flag g_mutex_lock = ATOMIC_FLAG_INIT;

struct MutexTableGuard {
  MutexTableGuard() {
    while (g_mutex_lock.test_and_set(std::memory_order_acquire)) sched_yield();
  }
  ~MutexTableGuard() { g_mutex_lock.clear(std::memory_order_release); }
};

MutexGrant*& mutex_head(uint64_t addr) {
  return g_mutex_heads[(static_cast<uint32_t>(addr >> 3) * 2654435761u) >> 24];
}

// Hold the table guard for lookup, accounting and unlinking. A sleeping waiter
// pins the entry until it takes a grant. An early drop pins it by its count.
MutexGrant* mutex_slot(uint64_t addr) {
  auto& head = mutex_head(addr);
  for (auto* slot = head; slot; slot = slot->next)
    if (slot->addr == addr) return slot;
  auto* slot = g_mutex_free;
  if (slot) {
    g_mutex_free = slot->next;
  } else {
    if (g_mutex_count == kMutexSlots) return nullptr;
    slot = &g_mutex_grants[g_mutex_count++];
  }
  slot->addr = addr;
  slot->waiters = 0;
  slot->grants.store(0);
  slot->next = head;
  head = slot;
  return slot;
}

void mutex_retire(MutexGrant* slot) {
  if (slot->waiters || slot->grants.load()) return;
  auto** link = &mutex_head(slot->addr);
  while (*link != slot) link = &(*link)->next;
  *link = slot->next;
  slot->next = g_mutex_free;
  g_mutex_free = slot;
}

// psynch read-write locks. libpthread keeps the lock's L/S/U sequence words and comes here
// only when a locker has to wait (psynch_rw_rdlock, psynch_rw_wrlock) or when the last
// holder leaves a lock that has waiters (psynch_rw_unlock: U has reached S and L carries
// K, E or W). What XNU's kern_synch.c does is done here: lockers queue by their sequence
// number; an unlock that finds all of them (L - U) queued grants the lowest, one writer or
// every reader below the lowest writer, and answers the bits libpthread folds into L and S;
// an unlock that came before its lockers is kept (a prepost) and granted by the locker
// that completes the count. After readers were granted with no writer behind them, a reader
// that still saw the K bit is let through at once (the overlap).
//
// A lock is known by its address in this process: one that processes share is not carried
// across them.
constexpr uint32_t kRwInc = 0x100, kRwCount = ~0xffu;
constexpr uint32_t kRwlK = 0x01, kRwlE = 0x02, kRwlW = 0x04, kRwlM = 0x40, kRwlI = 0x80;
constexpr uint32_t kRwsS = 0x01, kRwsSave = 0x04;

bool rw_lower(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x < y ? (y - x) < (kRwCount / 2) : (x - y) > (kRwCount / 2);
}
bool rw_higher(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x > y ? (x - y) < (kRwCount / 2) : (y - x) > (kRwCount / 2);
}
bool rw_same(uint32_t x, uint32_t y) { return (x & kRwCount) == (y & kRwCount); }

// How many lockers lie between two sequence words.
uint32_t rw_diff(uint32_t upto, uint32_t lowest) {
  upto &= kRwCount, lowest &= kRwCount;
  if (upto == lowest) return 0;
  if (rw_lower(upto, lowest)) std::swap(upto, lowest);
  uint32_t d = upto > lowest ? upto - lowest : (kRwCount - lowest) + upto + kRwInc;
  return d >> 8;
}

struct RwWaiter {
  RwWaiter* next = nullptr;
  uint32_t seq = 0;
  uint32_t bits = 0;  // what its call answers
  std::atomic<uint32_t> granted{0};
};

struct RwQueue {
  uint64_t addr = 0;
  RwWaiter* first[2] = {nullptr, nullptr};  // readers, writers: by sequence number
  uint32_t count[2] = {0, 0};
  bool init_cleared = false;   // the lock was seen reset (I bit) and what was kept is dropped
  bool overlap_guard = false;  // readers were granted and no writer waits
  uint32_t next_seq = kRwsS, last_seq = kRwsS, last_unlock_seq = kRwlI;
  uint32_t prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
  int64_t used_at = 0;  // seconds

  bool in_use() const { return count[0] || count[1] || prepost_count; }
  void clear() {
    next_seq = kRwsS, overlap_guard = false;
    prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
    last_unlock_seq = kRwlI, last_seq = kRwsS;
  }
};
constexpr int kRwQueues = 512;
constexpr int64_t kRwIdleSeconds = 10;  // XNU frees a queue nobody used for this long
RwQueue g_rw_queues[kRwQueues];
std::atomic<int> g_rw_lock{0};

void rw_table_lock() {
  while (g_rw_lock.exchange(1, std::memory_order_acquire)) sched_yield();
}
void rw_table_unlock() { g_rw_lock.store(0, std::memory_order_release); }

// The lock's queue, made if it has none. Null when every queue has waiters.
RwQueue* rw_queue(uint64_t addr) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  RwQueue* spare = nullptr;
  for (auto& q : g_rw_queues) {
    if (q.addr == addr) {
      // Left alone this long, it is the kernel's freed one: the lock starts over.
      if (!q.in_use() && now.tv_sec - q.used_at >= kRwIdleSeconds) {
        q.clear();
        q.init_cleared = false;
      }
      q.used_at = now.tv_sec;
      return &q;
    }
    if (q.in_use()) continue;
    // One never used, or else the one left alone the longest.
    if (!spare || (spare->addr && (!q.addr || q.used_at < spare->used_at))) spare = &q;
  }
  if (!spare) return nullptr;
  spare->clear();
  spare->init_cleared = false;
  spare->addr = addr;
  spare->used_at = now.tv_sec;
  return spare;
}

void rw_enqueue(RwQueue& q, int kind, RwWaiter* w) {
  RwWaiter** at = &q.first[kind];
  while (*at && !rw_higher((*at)->seq, w->seq)) at = &(*at)->next;
  w->next = *at;
  *at = w;
  ++q.count[kind];
}

// The first waiter of a kind leaves with `bits`.
void rw_wake_first(RwQueue& q, int kind, uint32_t bits) {
  RwWaiter* w = q.first[kind];
  q.first[kind] = w->next;
  --q.count[kind];
  w->bits = bits;
  w->granted.store(1, std::memory_order_release);
  syscall(SYS_futex, &w->granted, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

// Waiters of a kind up to a sequence number.
uint32_t rw_count_to(const RwQueue& q, int kind, uint32_t upto) {
  if (!q.count[kind] || rw_higher(q.first[kind]->seq, upto)) return 0;
  uint32_t n = 0;
  for (RwWaiter* w = q.first[kind]; w; w = w->next) {
    if (rw_higher(w->seq, upto)) break;
    ++n;
    if (rw_same(w->seq, upto)) break;
  }
  return n;
}

// The lock was reset in userspace (I bit): the first call to notice drops what was kept.
bool rw_check_init(RwQueue& q, uint32_t lgen) {
  if (!(lgen & kRwlI)) return false;
  if (!q.init_cleared) {
    q.clear();
    q.init_cleared = true;
  }
  return true;
}

// An unlock's grants (XNU: kwq_handle_unlock). `self` is -1 for an unlock; for a locker
// that completes a prepost it is its kind (0 reader, 1 writer) and `self_seq` its sequence
// number, and `self_granted` says whether it is among those granted. The update bits.
uint32_t rw_grant(RwQueue& q, uint32_t rw_wc, int self, uint32_t self_seq, bool* self_granted) {
  q.last_seq = rw_wc;
  q.last_unlock_seq = rw_wc & kRwCount;
  q.overlap_guard = false;
  if (self_granted) *self_granted = false;

  bool present[2];
  uint32_t low[2] = {0, 0};
  for (int k = 0; k < 2; ++k) {
    present[k] = q.count[k] || self == k;
    if (!present[k]) continue;
    low[k] = q.count[k] ? q.first[k]->seq : self_seq;
    if (q.count[k] && self == k && rw_lower(self_seq, low[k])) low[k] = self_seq;
  }
  if (!present[0] && !present[1]) return 0;

  uint32_t bits = 0;
  if (present[0] && !(present[1] && rw_lower(low[1], low[0]))) {
    // Readers: all of them, or those below the lowest writer.
    uint32_t n;
    bool mine = false;
    if (present[1]) {
      bits |= kRwlW | kRwlK;
      n = rw_count_to(q, 0, low[1]);
      mine = self == 0 && rw_lower(self_seq, low[1]);
    } else {
      q.overlap_guard = true;
      n = q.count[0];
      mine = self == 0;
    }
    if (mine) ++n;
    bits += n << 8;
    q.next_seq = (rw_wc & kRwCount) + bits;
    if (mine && self_granted) *self_granted = true;
    while (q.count[0] && (!present[1] || rw_lower(q.first[0]->seq, low[1]))) rw_wake_first(q, 0, bits);
  } else {
    // One writer.
    bits = kRwInc | kRwlK | kRwlE;
    if (self == 1 && low[1] == (self_seq & kRwCount)) {
      if (q.count[1]) bits |= kRwlW;
      if (self_granted) *self_granted = true;
    } else {
      if (q.count[1] > 1 || self == 1) bits |= kRwlW;
      rw_wake_first(q, 1, bits);
    }
    q.next_seq = (rw_wc & kRwCount) + bits;
  }
  return bits;
}

Sys psynch_rw_lock(int kind, const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;
  RwWaiter self;
  self.seq = seq;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  rw_check_init(*q, lgen);

  // A reader after readers were granted with no writer behind them: through at once.
  if (kind == 0 && q->overlap_guard && !(rw_wc & kRwsSave) && !(lgen & kRwlW) &&
      (rw_lower(rw_wc, q->next_seq) || rw_same(rw_wc, q->next_seq) ||
       rw_higher(q->last_seq, rw_wc) || rw_same(q->last_seq, rw_wc))) {
    q->next_seq += kRwInc;
    uint32_t bits = kRwInc | (q->next_seq & 0xff) | kRwlM;
    rw_table_unlock();
    return Sys::ok(bits);
  }

  // An unlock came before its lockers: the one that completes their count grants.
  if (q->prepost_count && (rw_lower(seq, q->prepost_lseq) || rw_same(seq, q->prepost_lseq))) {
    if (--q->prepost_count == 0) {
      uint32_t sseq = q->prepost_sseq;
      q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      q->init_cleared = false;
      bool mine = false;
      uint32_t bits = rw_grant(*q, sseq, kind, seq, &mine);
      if (mine) {
        rw_table_unlock();
        return Sys::ok(bits);
      }
    }
  }

  rw_enqueue(*q, kind, &self);
  rw_table_unlock();
  while (!self.granted.load(std::memory_order_acquire)) {
    syscall(SYS_futex, &self.granted, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
    if (exec_stop_requested()) {
      // The queue links to a waiter on this thread's stack.
      rw_table_lock();
      if (!self.granted.load(std::memory_order_acquire)) {
        RwWaiter** pos = &q->first[kind];
        while (*pos && *pos != &self) pos = &(*pos)->next;
        if (*pos) {
          *pos = self.next;
          --q->count[kind];
        }
      }
      rw_table_unlock();
      return Sys::fail(d::EINTR_);
    }
  }
  return Sys::ok(self.bits);
}

Sys psynch_rw_unlock(const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), ugen = static_cast<uint32_t>(a[2]);
  uint32_t rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  bool init = rw_check_init(*q, lgen);
  uint32_t bits = 0;
  // Older than the last unlock handled: a spurious one.
  if (q->last_unlock_seq == kRwlI || !rw_lower(ugen, q->last_unlock_seq)) {
    uint32_t want = rw_diff(lgen, ugen);
    uint32_t have = rw_count_to(*q, 0, seq);
    if (have < want) have += rw_count_to(*q, 1, seq);
    if (have == 0 || have < want) {
      // Lockers still on their way in: kept for them.
      if ((q->prepost_sseq & kRwsS) || rw_higher(rw_wc, q->prepost_sseq) || rw_same(rw_wc, q->prepost_sseq)) {
        q->prepost_count = want - have;
        q->prepost_lseq = seq;
        q->prepost_sseq = rw_wc;
        bits = lgen;
      }
    } else {
      if (init) q->init_cleared = false;
      q->prepost_count = 0, q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      bits = rw_grant(*q, rw_wc, -1, 0, nullptr);
    }
  }
  rw_table_unlock();
  return Sys::ok(bits);
}

// Waiters per unfair-lock address in this process. XNU returns how many waiters remain
// after this one leaves: libplatform keeps the lock's "waiters" bit from it (its unlock
// then wakes the next one), and pthread_dependency_wait_np accepts only 0.
struct UlockWaiters {
  uint64_t addr;
  int32_t n;
};
constexpr int kUlockSlots = 512;
UlockWaiters g_ulock_waiters[kUlockSlots];
std::atomic<int> g_ulock_waiters_lock{0};

}  // namespace

void reset_sync_after_fork() {
  memobj::reset_lock_after_fork();
  for (auto& w : g_ulock_waiters) w = {0, 0};
  g_ulock_waiters_lock.store(0);
  // A sibling might have been changing a chain at fork. Discard all roots.
  for (auto& head : g_mutex_heads) head = nullptr;
  g_mutex_free = nullptr;
  g_mutex_count = 0;
  g_mutex_lock.clear();
  for (auto& q : g_rw_queues) q = RwQueue{};
  g_rw_lock.store(0);
}

namespace {

Sys psynch_mutexwait(uint64_t m) {
  MutexGrant* slot;
  {
    MutexTableGuard guard;
    slot = mutex_slot(m);
    if (!slot) return Sys::fail(d::ENOMEM_);
    ++slot->waiters;
  }
  for (;;) {
    if (!slot->grants.load() && !exec_stop_requested())
      syscall(SYS_futex, &slot->grants, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
    MutexTableGuard guard;
    // A retiring peer must release its slot without consuming a handoff.
    const bool retiring = exec_stop_requested();
    if (!retiring) {
      if (!slot->grants.load()) continue;
      slot->grants.fetch_sub(1);
    }
    --slot->waiters;
    mutex_retire(slot);
    return retiring ? Sys::fail(d::EINTR_) : Sys::ok(0);
  }
}

Sys psynch_mutexdrop(uint64_t m) {
  MutexGrant* slot;
  {
    MutexTableGuard guard;
    slot = mutex_slot(m);
    if (!slot) return Sys::fail(d::ENOMEM_);
    slot->grants.fetch_add(1);
    if (!slot->waiters) return Sys::ok(0);
  }
  syscall(SYS_futex, &slot->grants, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

void ulock_waiters_lock() {
  while (g_ulock_waiters_lock.exchange(1, std::memory_order_acquire)) sched_yield();
}
void ulock_waiters_unlock() { g_ulock_waiters_lock.store(0, std::memory_order_release); }

void ulock_waiter_enter(uint64_t addr) {
  ulock_waiters_lock();
  int free_slot = -1;
  for (int i = 0; i < kUlockSlots; ++i) {
    if (g_ulock_waiters[i].n > 0 && g_ulock_waiters[i].addr == addr) {
      ++g_ulock_waiters[i].n;
      ulock_waiters_unlock();
      return;
    }
    if (free_slot < 0 && g_ulock_waiters[i].n == 0) free_slot = i;
  }
  if (free_slot >= 0) g_ulock_waiters[free_slot] = {addr, 1};
  ulock_waiters_unlock();
}

// Leaves and returns the waiters that remain.
int ulock_waiter_leave(uint64_t addr) {
  ulock_waiters_lock();
  int left = 0;
  for (auto& w : g_ulock_waiters)
    if (w.n > 0 && w.addr == addr) {
      left = --w.n;
      break;
    }
  ulock_waiters_unlock();
  return left;
}

Sys do_ulock_wait(uint32_t op, uint64_t addr, uint64_t value, uint64_t timeout_ns) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  if (!vm::range_in_guest(addr, ulock_64(type) ? 8 : 4)) return ulock_result(op, d::EFAULT_);
  if (ulock_64(type)) {
    uint64_t cur;
    memcpy(&cur, gp<uint8_t>(addr), 8);
    if (cur != value) return ulock_result(op, 0);
  }
  struct timespec ts, *tp = nullptr;
  if (timeout_ns) {
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000ull);
    tp = &ts;
  }
  // Unfair locks report the waiters that remain (process-private ones are counted here;
  // a shared one across processes reports one, which costs at most a needless wake).
  bool unfair = type == 2 || type == 4;
  if (type == 2) ulock_waiter_enter(addr);
  long r = syscall(SYS_futex, addr, shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE,
                   static_cast<uint32_t>(value), tp, 0, 0);
  int err = r < 0 ? errno : 0;
  uint64_t left = type == 2 ? static_cast<uint64_t>(ulock_waiter_leave(addr)) : 1;
  if (err == ETIMEDOUT) return ulock_result(op, d::ETIMEDOUT_);
  if (err == EINTR) return ulock_result(op, d::EINTR_);
  if (err && err != EAGAIN) return ulock_result(op, d::err(err));
  return unfair ? Sys::ok(left) : ulock_result(op, 0);  // EAGAIN: the value changed
}

Sys do_ulock_wake(uint32_t op, uint64_t addr) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  bool all = op & 0x100;  // ULF_WAKE_ALL
  long r = syscall(SYS_futex, addr, shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE, all ? 0x7fffffff : 1, 0, 0, 0);
  if (r < 0) return ulock_result(op, d::err(errno));
  if (r == 0) return ulock_result(op, d::ENOENT_);
  return ulock_result(op, 0);
}

[[noreturn]] void do_exit(int status) {
  ILOG(kTrap, "exit(%d)", status);
  proc::on_exit(status << 8);
  _exit(status);
}

// The eventlink traps answer as libsystem_kernel unpacks them: the count in the low 56
// bits, the kern_return_t in the high 8 (and never an errno).
Sys eventlink_result(uint64_t kr, uint64_t count) {
  return Sys::ok(kr << 56 | (count & 0x00FFFFFFFFFFFFFFull));
}

// (port, wait count, [signal count,] deadline, clock id, option): a deadline in mach
// absolute time, 0 for none; MELSW_OPTION_NO_WAIT (1) does not wait at all.
Sys eventlink_wait_trap(const uint64_t* a, bool signal) {
  const uint64_t deadline = a[signal ? 3 : 2], option = a[signal ? 5 : 4];
  int64_t timeout_ns = -1;
  if (option & 1) {
    timeout_ns = 0;
  } else if (deadline) {
    const uint64_t now = commpage::absolute_time();
    if (deadline <= now) {
      timeout_ns = 0;
    } else {
      const unsigned __int128 ns = static_cast<unsigned __int128>(deadline - now) * commpage::kTimebaseNumer /
                                   commpage::kTimebaseDenom;
      timeout_ns = ns > INT64_MAX ? -1 : static_cast<int64_t>(ns);
    }
  }
  uint64_t count = a[1];
  uint64_t kr = ipc::eventlink_wait(static_cast<uint32_t>(a[0]), &count, signal, timeout_ns);
  return eventlink_result(kr, count);
}

}  // namespace

static bool is_loopback_addr(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    static constexpr uint8_t kV6Lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static constexpr uint8_t kV4Map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(a6.s6_addr, kV6Lo, 16) == 0 ||
           (memcmp(a6.s6_addr, kV4Map, 12) == 0 && a6.s6_addr[12] == 127);
  }
  return false;
}

static bool is_loopback_darwin_addr(uint64_t addr, uint64_t len) {
  if (!addr || len < 8 || !vm::range_in_guest(addr, len < 28 ? len : 28)) return false;
  const auto* p = gp<uint8_t>(addr);
  uint8_t af = p[1];
  if (af == 2 /*AF_INET*/ && len >= 8) return p[4] == 127;
  if (af == 30 /*Darwin AF_INET6*/ && len >= 24) {
    static constexpr uint8_t kV6Lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static constexpr uint8_t kV4Map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(p + 8, kV6Lo, 16) == 0 || (memcmp(p + 8, kV4Map, 12) == 0 && p[20] == 127);
  }
  return false;
}

// Count successful guest file I/O (virtual disk) and IPv4/IPv6 socket transfers,
// excluding pipes, Mach traffic and host-side bookkeeping. TCP packet counts are
// estimated from byte lengths using a 1460-byte MSS; loopback transfers are charged
// to lo0 rather than en0.
static Sys transfer(int fd, bool write, Sys result, uint64_t darwin_peer = 0, uint64_t darwin_peer_len = 0) {
  if (result.err || !result.v0 || !identity::mac()) return result;
  struct stat st{};
  if (fstat(fd, &st)) return result;
  if (S_ISREG(st.st_mode)) {
    auto& t = proc::transfers();
    (write ? t.writes : t.reads).fetch_add(1, std::memory_order_relaxed);
    (write ? t.written_bytes : t.read_bytes).fetch_add(result.v0, std::memory_order_relaxed);
  } else if (S_ISSOCK(st.st_mode)) {
    int domain = 0, type = 0;
    socklen_t len = sizeof domain;
    if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6)) {
      len = sizeof type;
      bool is_tcp = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_STREAM;
      bool is_lo = is_loopback_darwin_addr(darwin_peer, darwin_peer_len);
      if (!is_lo) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof ss;
        if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) {
          is_lo = is_loopback_addr(ss);
        } else {
          slen = sizeof ss;
          if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) is_lo = is_loopback_addr(ss);
        }
      }
      uint64_t pkts = is_tcp ? (result.v0 + 1459) / 1460 : 1;
      if (!pkts) pkts = 1;
      proc::record_net(is_tcp, write, is_lo, result.v0, pkts);
    }
  }
  return result;
}

// Darwin positioned writes ignore O_APPEND. Linux 6.12 in the VM supports
// RWF_NOAPPEND (linux/fs.h), which leaves the shared file description alone.
ssize_t positioned_writev(int fd, const iovec* vec, int count, off_t offset) {
  // pwritev2 treats -1 as a request to use and update the file position.
  if (offset < 0) return pwritev(fd, vec, count, offset);
  constexpr int no_append = 0x20;
  return syscall(SYS_pwritev2, fd, vec, count, offset, 0, no_append);
}

ssize_t positioned_write(int fd, void* buf, size_t len, off_t offset) {
  const iovec vec{buf, len};
  return positioned_writev(fd, &vec, 1, offset);
}

Sys positioned_io(int fd, bool writing, uint64_t buf, size_t len, int64_t offset, bool streams) {
  void* p = gp<void>(buf);
  ssize_t r = writing ? positioned_write(fd, p, len, offset) : pread(fd, p, len, offset);
  bool stream = streams && r < 0 && errno == ESPIPE;
  if (stream) r = writing ? write(fd, p, len) : read(fd, p, len);
  if (!writing && r < 0 && errno == EFAULT && memobj::prepare_write(buf, len))
    r = stream ? read(fd, p, len) : pread(fd, p, len, offset);
  return transfer(fd, writing, host(r));
}

// dyld has said it is done with map_with_linking_np (DYLD_VM_END_MWL); a new image starts anew.
bool g_mwl_done = false;
void reset_map_with_linking() { g_mwl_done = false; }

// sendfile's headers, trailers and what was read of the file: all of `iov`, or an errno.
static int send_vectors(int out, iovec* iov, int count, off_t* sent) {
  while (true) {
    proc::stay_if_ending();
    while (count && !iov->iov_len) ++iov, --count;
    if (!count) return 0;
    msghdr message{};
    message.msg_iov = iov;
    message.msg_iovlen = static_cast<size_t>(count);
    ssize_t put = sendmsg(out, &message, MSG_NOSIGNAL);
    if (put < 0) return d::err(errno);
    *sent += put;
    for (size_t left = static_cast<size_t>(put); left;) {
      const size_t part = std::min(left, iov->iov_len);
      iov->iov_base = static_cast<uint8_t*>(iov->iov_base) + part;
      iov->iov_len -= part;
      left -= part;
      if (!iov->iov_len) ++iov, --count;
    }
  }
}

// sendfile(fd, s, offset, off_t* nbytes, struct sf_hdtr*, flags): from a regular file to a
// connected stream socket, with XNU's checks in XNU's order (which upstream iDroid's #4526 found
// out). As a limit, *nbytes (0: up to the end of the file) counts the headers and not the
// trailers; `sent`, which goes back there on success and on failure, counts both. The file's own
// offset stays.
static Sys send_file(const uint64_t* a, off_t* sent) {
  const int in = static_cast<int>(a[0]), out = static_cast<int>(a[1]);
  const off_t offset = static_cast<off_t>(a[2]);
  struct stat st{};
  if (fstat(in, &st)) return Sys::fail(d::err(errno));
  if (S_ISSOCK(st.st_mode)) return Sys::fail(d::ENOTSUP_);
  if ((fcntl(in, F_GETFL) & O_ACCMODE) == O_WRONLY) return Sys::fail(d::EBADF_);
  if (!S_ISREG(st.st_mode)) return Sys::fail(d::ENOTSUP_);
  int type = 0;
  socklen_t len = sizeof type;
  if (getsockopt(out, SOL_SOCKET, SO_TYPE, &type, &len)) return Sys::fail(d::err(errno));
  if (type != SOCK_STREAM) return Sys::fail(d::EINVAL_);
  sockaddr_storage peer;
  len = sizeof peer;
  if (getpeername(out, reinterpret_cast<sockaddr*>(&peer), &len)) return Sys::fail(d::err(errno));
  if (offset < 0 || !a[3] || static_cast<int>(a[5])) return Sys::fail(d::EINVAL_);
  off_t limit = 0;
  if (!copy_in(&limit, a[3], sizeof limit)) return Sys::fail(d::EFAULT_);
  struct {  // <sys/socket.h>'s struct sf_hdtr
    uint64_t headers;
    int32_t hdr_cnt, pad0;
    uint64_t trailers;
    int32_t trl_cnt, pad1;
  } hdtr{};
  static_assert(sizeof hdtr == 32);
  if (a[4] && !copy_in(&hdtr, a[4], sizeof hdtr)) return Sys::fail(d::EFAULT_);
  auto vectors = [&](uint64_t addr, int32_t count) -> int {
    if (count <= 0 || count > 1024) return d::EINVAL_;
    std::vector<iovec> iov(static_cast<size_t>(count));
    if (!copy_in(iov.data(), addr, iov.size() * sizeof(iovec))) return d::EFAULT_;
    return send_vectors(out, iov.data(), count, sent);
  };
  if (hdtr.headers)
    if (int e = vectors(hdtr.headers, hdtr.hdr_cnt)) return Sys::fail(e);
  off_t left = st.st_size - offset;
  if (limit) left = std::min(left, limit > *sent ? limit - *sent : 0);
  std::vector<uint8_t> buf(left > 0 ? std::min<off_t>(left, 64 * 1024) : 0);
  for (off_t done = 0; done < left;) {
    ssize_t got = pread(in, buf.data(), std::min<off_t>(left - done, static_cast<off_t>(buf.size())), offset + done);
    if (got < 0) return Sys::fail(d::err(errno));
    if (!got) break;  // the file got shorter
    iovec data{buf.data(), static_cast<size_t>(got)};
    if (int e = send_vectors(out, &data, 1, sent)) return Sys::fail(e);
    done += got;
  }
  if (hdtr.trailers)
    if (int e = vectors(hdtr.trailers, hdtr.trl_cnt)) return Sys::fail(e);
  return Sys::ok();
}

Sys bsd(Ctx& c, int n, const uint64_t* a) {
  switch (n) {
    case B_exit: do_exit(static_cast<int>(a[0]));
    case B_read: case B_read_nocancel: {
      ssize_t r = read(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2]))
        r = read(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      return transfer(a[0], false, host(r));
    }
    case B_write: case B_write_nocancel: {
      if (torch::is_inherited_writable(static_cast<int>(a[0]))) return Sys::fail(d::EPERM_);
      if (net_route_fd(static_cast<int>(a[0]))) return net_route_write(static_cast<int>(a[0]), a[1], a[2]);
      if (net_ctl_fd(static_cast<int>(a[0]))) {
        if (a[2] > 65536) return Sys::fail(d::EINVAL_);
        if (a[2] && !vm::range_in_guest(a[1], a[2])) return Sys::fail(d::EFAULT_);
        return net_ctl_write(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      }
      if (log_on(Log::kTrap) && a[2] < 1024) {
        char t[200];
        size_t m = a[2] < sizeof t - 1 ? a[2] : sizeof t - 1;
        memcpy(t, gp<char>(a[1]), m);
        for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
        t[m] = 0;
        logf("  write fd %d: %s", static_cast<int>(a[0]), t);
      }
      nosigpipe::Quiet quiet(static_cast<int>(a[0]));
      long r;
      iovec one{gp<void>(a[1]), a[2]};
      if (net_dgram_write(static_cast<int>(a[0]), &one, 1, &r)) return transfer(a[0], true, host(r));
      r = write(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      if (r < 0 && net_lo_reconnect(static_cast<int>(a[0]))) r = write(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      if (r < 0 && errno == EBADF && (a[0] == 1 || a[0] == 2)) {
        // stdout/stderr closed by the guest's setup: keep the text in the kernel log.
        logf("[pid %d fd %d] %.*s", proc::self_pid(), static_cast<int>(a[0]),
             static_cast<int>(a[2] > 900 ? 900 : a[2]), gp<char>(a[1]));
      }
      return transfer(a[0], true, host(r));
    }
    case B_aio_fsync: case B_aio_return: case B_aio_suspend: case B_aio_suspend_nocancel:
    case B_aio_cancel: case B_aio_error: case B_aio_read: case B_aio_write: case B_lio_listio:
      return aio_call(c, n, a);
    case B_pread: case B_pread_nocancel:
      return positioned_io(static_cast<int>(a[0]), false, a[1], a[2], static_cast<int64_t>(a[3]), false);
    case B_pwrite: case B_pwrite_nocancel:
      return positioned_io(static_cast<int>(a[0]), true, a[1], a[2], static_cast<int64_t>(a[3]), false);
    case B_preadv: case B_preadv_nocancel:
      return transfer(a[0], false, host(preadv(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]), static_cast<off_t>(a[3]))));
    case B_pwritev: case B_pwritev_nocancel:
      return transfer(a[0], true, host(positioned_writev(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]), static_cast<off_t>(a[3]))));
    // Guarded variants (fd, guard*, ...): the guard only makes misuse of the fd fatal.
    case B_guarded_write_np: {
      if (torch::is_inherited_writable(static_cast<int>(a[0]))) return Sys::fail(d::EPERM_);
      nosigpipe::Quiet quiet(static_cast<int>(a[0]));
      return transfer(a[0], true, host(write(static_cast<int>(a[0]), gp<void>(a[2]), a[3])));
    }
    case B_guarded_pwrite_np:
      return transfer(a[0], true, host(positioned_write(static_cast<int>(a[0]), gp<void>(a[2]), a[3], static_cast<off_t>(a[4]))));
    case B_guarded_writev_np: {
      if (torch::is_inherited_writable(static_cast<int>(a[0]))) return Sys::fail(d::EPERM_);
      nosigpipe::Quiet quiet(static_cast<int>(a[0]));
      return transfer(a[0], true, host(writev(static_cast<int>(a[0]), gp<iovec>(a[2]), static_cast<int>(a[3]))));
    }
    case B_readv: case B_readv_nocancel: {
      auto* iov = gp<iovec>(a[1]);
      int cnt = static_cast<int>(a[2]);
      ssize_t r = readv(static_cast<int>(a[0]), iov, cnt);
      if (r < 0 && errno == EFAULT && cnt > 0 && cnt <= 1024) {
        bool hit = false;
        for (int i = 0; i < cnt; ++i)
          hit |= memobj::prepare_write(reinterpret_cast<uint64_t>(iov[i].iov_base), iov[i].iov_len);
        if (hit) r = readv(static_cast<int>(a[0]), iov, cnt);
      }
      return transfer(a[0], false, host(r));
    }
    case B_writev: case B_writev_nocancel: {
      if (torch::is_inherited_writable(static_cast<int>(a[0]))) return Sys::fail(d::EPERM_);
      if (net_ctl_fd(static_cast<int>(a[0]))) {
        int cnt = static_cast<int>(a[2]);
        if (cnt < 0 || cnt > 64 || (cnt > 0 && !vm::range_in_guest(a[1], static_cast<size_t>(cnt) * sizeof(iovec))))
          return Sys::fail(d::EINVAL_);
        const iovec* v = gp<iovec>(a[1]);
        std::vector<uint8_t> flat;
        for (int k = 0; k < cnt; ++k) {
          if (v[k].iov_len > 65536 - flat.size()) return Sys::fail(d::EINVAL_);
          uint64_t base = reinterpret_cast<uint64_t>(v[k].iov_base);
          if (v[k].iov_len && !vm::range_in_guest(base, v[k].iov_len)) return Sys::fail(d::EFAULT_);
          const auto* p = static_cast<const uint8_t*>(v[k].iov_base);
          flat.insert(flat.end(), p, p + v[k].iov_len);
        }
        return net_ctl_write(static_cast<int>(a[0]), flat.data(), flat.size());
      }
      if (log_on(Log::kTrap) && (a[0] == 1 || a[0] == 2)) {
        const iovec* v = gp<iovec>(a[1]);
        for (int k = 0; k < static_cast<int>(a[2]) && k < 8; ++k) {
          char t[600];
          size_t m = v[k].iov_len < sizeof t - 1 ? v[k].iov_len : sizeof t - 1;
          memcpy(t, v[k].iov_base, m);
          for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
          t[m] = 0;
          logf("  writev fd %d: %s", static_cast<int>(a[0]), t);
        }
      }
      nosigpipe::Quiet quiet(static_cast<int>(a[0]));
      long r;
      if (net_dgram_write(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]), &r))
        return transfer(a[0], true, host(r));
      r = writev(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]));
      if (r < 0 && net_lo_reconnect(static_cast<int>(a[0])))
        r = writev(static_cast<int>(a[0]), gp<iovec>(a[1]), static_cast<int>(a[2]));
      return transfer(a[0], true, host(r));
    }
    case B_guarded_close_np:
    case B_close: case B_close_nocancel: {
      int fd = static_cast<int>(a[0]);
      if (proc::is_kernel_fd(fd)) return Sys::fail(d::EBADF_);
      if (fd >= 0) {
        if (int err = kevent::fd_closed(fd)) return Sys::fail(err);
        net_fd_closed(fd);
      }
      int lo = fd >= 0 ? net_lo_closing(fd) : -1;
      Sys r = host(close(fd));
      net_lo_closed(lo);
      return r;
    }
    case B_lseek: {
      // Darwin numbers SEEK_HOLE 3 and SEEK_DATA 4, Linux the other way round.
      int whence = static_cast<int>(a[2]);
      if (whence == 3) whence = SEEK_HOLE;
      else if (whence == 4) whence = SEEK_DATA;
      return host(lseek(static_cast<int>(a[0]), static_cast<off_t>(a[1]), whence));
    }
    // Guarded descriptors (path, guard*, guardflags, flags, mode): the guard only makes
    // misuse of the fd fatal, so they are plain descriptors here.
    case B_change_fdguard_np: {
      // (fd, guard*, guardflags, nguard*, nguardflags, fdflagsp*): guards are not enforced
      // here, but preserve XNU's FD_CLOEXEC transition and return the previous fd flags.
      int fd = static_cast<int>(a[0]);
      if (a[5] && !vm::range_in_guest(a[5], sizeof(int))) return Sys::fail(d::EFAULT_);
      int old_flags = fcntl(fd, F_GETFD);
      if (old_flags < 0) return Sys::fail(d::err(errno));
      int new_flags = old_flags;
      if (a[3] && (a[4] & 2 /*GUARD_DUP*/)) {
        new_flags = FD_CLOEXEC;
      } else if (!a[3]) {
        new_flags = a[5] ? (*gp<int>(a[5]) & FD_CLOEXEC) : 0;
      }
      if (new_flags != old_flags && fcntl(fd, F_SETFD, new_flags) < 0) return Sys::fail(d::err(errno));
      if (a[5]) *gp<int>(a[5]) = old_flags;
      return Sys::ok();
    }
    case B_guarded_open_np: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[4]));
    case B_guarded_open_dprotected_np: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[6]));
    case B_open: case B_open_nocancel: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[2]));
    // (path, flags, class, dpflags, mode) / (fd, path, flags, class, dpflags, mode): data
    // protection classes do not exist here; the file is opened as usual.
    case B_open_dprotected_np: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]));
    case B_openat_dprotected_np: return do_open(static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[5]));
    case B_open_extended:
      return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]), a[5], a[2], a[3]);
    case B_openat: case B_openat_nocancel: return do_open(static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[3]));
    case B_dup: return duplicated(static_cast<int>(a[0]), dup(static_cast<int>(a[0])));
    case B_dup2: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]), lo = -1;
      if (proc::is_kernel_fd(to)) return Sys::fail(d::EBADF_);
      if (from != to && to >= 0 && fcntl(from, F_GETFD) >= 0) {
        if (int err = kevent::fd_closed(to)) return Sys::fail(err);
        net_fd_closed(to);
        lo = net_lo_closing(to);
      }
      Sys r = duplicated(from, dup2(from, to));
      net_lo_closed(lo);
      return r;
    }
    case B_dup3: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]), flags = static_cast<int>(a[2]), lo = -1;
      if (flags & ~(d::O_CLOEXEC_ | d::O_CLOFORK_)) return Sys::fail(d::EINVAL_);
      if (from == to) return Sys::fail(d::EINVAL_);
      if (proc::is_kernel_fd(to)) return Sys::fail(d::EBADF_);
      if (to >= 0 && fcntl(from, F_GETFD) >= 0) {
        if (int err = kevent::fd_closed(to)) return Sys::fail(err);
        net_fd_closed(to);
        lo = net_lo_closing(to);
      }
      Sys r = duplicated(from, dup3(from, to, (flags & d::O_CLOEXEC_) ? O_CLOEXEC : 0),
                         flags & d::O_CLOFORK_);
      net_lo_closed(lo);
      return r;
    }
    case B_fstat64: {
      int fd = static_cast<int>(a[0]);
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      // Resolve the fd's host path once: reused for disk detection, immutable-system
      // xattr skipping, default_owner, and volume_dev (instead of three readlinks).
      char hp_buf[path::kMax];
      const char* hp = nullptr;
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        char proc[64];
        snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
        ssize_t n = readlink(proc, hp_buf, sizeof hp_buf - 1);
        if (n > 0) { hp_buf[n] = 0; hp = hp_buf; }
      }
      // (Whether it was opened by its block or its raw name is not kept: raw.)
      uint32_t rdev;
      if (S_ISREG(st.st_mode) && host_path_is_disk(hp, &rdev)) {
        disk_stat(&st, true, rdev);
        d::stat_from_linux(st, gp<d::stat64_>(a[1]));
        gp<d::stat64_>(a[1])->rdev = static_cast<int32_t>(rdev);  // Darwin's already (iokit)
        return Sys::ok();
      }
      d::apply_guest_mode(st, hp, fd);
      d::stat_from_linux(st, gp<d::stat64_>(a[1]));
      gp<d::stat64_>(a[1])->flags = d::get_guest_flags(hp, fd);
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
        int32_t dev = hp ? volume_dev(hp) : volume_dev(fd);
        if (dev >= 0) gp<d::stat64_>(a[1])->dev = dev;
      }
      return Sys::ok();
    }
    case B_stat64: case B_lstat64: case B_stat64_extended: case B_lstat64_extended: {
      char hp[path::kMax];
      bool follow = n == B_stat64 || n == B_stat64_extended;
      if (int e = path::resolve(gstr(a[0]), follow, hp)) return Sys::fail(e);
      Sys r = do_stat(hp, follow, a[1]);
      if (!r.err && (n == B_stat64_extended || n == B_lstat64_extended))
        r.err = acl::stat_extended(hp, -1, follow, a[2], a[3]);
      return r;
    }
    case B_fstat64_extended: {
      uint64_t args[2] = {a[0], a[1]};
      Sys r = bsd(c, B_fstat64, args);
      if (!r.err) r.err = acl::stat_extended(nullptr, static_cast<int>(a[0]), true, a[2], a[3]);
      return r;
    }
    case B_fstatat64: {
      char hp[path::kMax];
      bool follow = !(a[3] & d::AT_SYMLINK_NOFOLLOW_);
      if (int e = at_path(static_cast<int64_t>(a[0]), a[1], follow, hp)) return Sys::fail(e);
      return do_stat(hp, follow, a[2]);
    }
    case B_access: case B_faccessat: {
      char hp[path::kMax];
      int e = n == B_access ? path::resolve(gstr(a[0]), true, hp)
                            : at_path(static_cast<int64_t>(a[0]), a[1], true, hp);
      if (e) return Sys::fail(e);
      bool raw;
      uint32_t rdev;
      if (disk_node(hp, &raw, &rdev, nullptr)) return Sys::ok();
      int amode = static_cast<int>(n == B_access ? a[1] : a[2]) & 7;
      if (!strcmp(hp, torch::kDevice)) {
        return (amode & X_OK) ? Sys::fail(d::EACCES_) : Sys::ok();
      }
      if ((amode & W_OK) && d::is_macos_sealed_host_path(hp)) return Sys::fail(d::EROFS_);
      const bool use_eff = n == B_faccessat && (a[3] & d::AT_EACCESS_);
      int r = access_guest(hp, amode, use_eff);
      return r ? Sys::fail(r) : Sys::ok();
    }
    case B_access_extended: {
      // (accessx_descriptor* entries, size, int* results, uid): descriptors {name offset,
      // flags, pad[2]} then the names; an offset of 0 reuses the previous name. Each
      // result is an errno. The extended rights (delete, append, ...) map onto W_OK.
      const uint8_t* base = gp<uint8_t>(a[0]);
      uint32_t first;
      memcpy(&first, base, 4);
      uint32_t count = first / 16;
      if (!count || first > a[1]) return Sys::fail(d::EINVAL_);
      const char* name = nullptr;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t off;
        int32_t flags;
        memcpy(&off, base + i * 16, 4);
        memcpy(&flags, base + i * 16 + 4, 4);
        if (off) name = reinterpret_cast<const char*>(base + off);
        int32_t res = d::EINVAL_;
        char hp[path::kMax];
        if (name && !(res = path::resolve(name, true, hp))) {
          int mode = 0;
          if (flags & ((1 << 9) | 4)) mode |= R_OK;
          if (flags & ((1 << 11) | 1)) mode |= X_OK;
          if (flags & (0x1ff400 | 2) & ~(1 << 11)) mode |= W_OK;
          if ((mode & W_OK) && d::is_macos_sealed_host_path(hp)) res = d::EROFS_;
          else res = access_guest(hp, mode, true);
        }
        if (a[2]) memcpy(gp<uint8_t>(a[2]) + i * 4, &res, 4);
      }
      return Sys::ok();
    }
    case B_readlink: case B_readlinkat: {
      char hp[path::kMax];
      int e = n == B_readlink ? path::resolve(gstr(a[0]), false, hp)
                              : at_path(static_cast<int64_t>(a[0]), a[1], false, hp);
      if (e) return Sys::fail(e);
      return n == B_readlink ? host(readlink(hp, gp<char>(a[1]), a[2]))
                             : host(readlink(hp, gp<char>(a[2]), a[3]));
    }
    case B_getdirentries64: return do_getdirentries64(a);
    case B_fcntl: case B_fcntl_nocancel: return do_fcntl(a);
    case B_ioctl: {
      // isatty(): TIOCGETA. Answer "not a tty" except for real terminals.
      const uint32_t req = static_cast<uint32_t>(a[1]);
      const int fd = static_cast<int>(a[0]);
      if (req == 0x40487413u || req == 0x80487414u || req == 0x80487415u || req == 0x80487416u)
        return do_ioctl_termios(fd, req, a[2]);
      if (req == 0x4004741au || req == 0x8004741bu)  // TIOCGETD, TIOCSETD
        return do_ioctl_ldisc(fd, req, a[2]);
      if (req == 0x40087468u)  // TIOCGWINSZ
        return host(ioctl(fd, 0x5413, gp<void>(a[2])));
      if (req == 0x80087467u)  // TIOCSWINSZ
        return host(ioctl(fd, 0x5414, gp<void>(a[2])));
      if (req == 0x4004667au && isatty(fd)) {  // FIODTYPE (sys/filio.h) on a terminal: D_TTY (sys/conf.h)
        // What ttyname asks first; anything else stays unanswered, as before.
        if (!vm::range_in_guest(a[2], 4)) return Sys::fail(d::EFAULT_);
        *gp<int32_t>(a[2]) = 3;
        return Sys::ok();
      }
      if (req == 0x20007454u)  // TIOCPTYGRANT
        return Sys::ok();
      if (req == 0x20007452u) {  // TIOCPTYUNLK -> Linux TIOCSPTLCK(0)
        int unlock = 0;
        return host(ioctl(fd, 0x40045431u, &unlock));
      }
      if (req == 0x40807453u) {  // TIOCPTYGNAME -> Linux TIOCGPTN -> "/dev/ttysNNN" (path.cpp)
        unsigned int ptn = 0;
        if (ioctl(fd, 0x80045430u, &ptn) != 0) return Sys::fail(d::err(errno));
        char pty[128] = {};
        snprintf(pty, sizeof pty, ptn < 1000 ? "/dev/ttys%03u" : "/dev/pts/%u", ptn);
        if (a[2]) memcpy(gp<void>(a[2]), pty, sizeof pty);
        return Sys::ok();
      }
      if (req == 0x20007461u)  // TIOCSCTTY -> Linux TIOCSCTTY
        return host(ioctl(fd, 0x540Eu, 0));
      if (req == 0x40047477u) {  // TIOCGPGRP -> Linux TIOCGPGRP (translate host -> guest pgid)
        if (!a[2]) return Sys::fail(d::EFAULT_);
        pid_t hpgrp = 0;
        if (ioctl(fd, 0x540Fu, &hpgrp) != 0) return Sys::fail(d::err(errno));
        int32_t gpgrp = proc::guest_pgid_of_host(static_cast<int32_t>(hpgrp));
        memcpy(gp<void>(a[2]), &gpgrp, 4);
        return Sys::ok();
      }
      if (req == 0x80047476u) {  // TIOCSPGRP -> Linux TIOCSPGRP (translate guest -> host pgid)
        if (!a[2]) return Sys::fail(d::EFAULT_);
        int32_t gpgrp = 0;
        memcpy(&gpgrp, gp<void>(a[2]), 4);
        if (gpgrp <= 0) return Sys::fail(d::EINVAL_);
        pid_t hpgrp = proc::host_pgid_of_guest(gpgrp);
        if (hpgrp <= 0) return Sys::fail(d::EPERM_);
        return host(ioctl(fd, 0x5410u, &hpgrp));
      }
      Sys net_res;
      if (wifi::handle_ioctl(fd, req, a[2], &net_res)) return net_res;
      if (net_ioctl(fd, req, a[2], &net_res)) return net_res;
      if ((req & 0xff00u) == ('s' << 8) && fsevents::handle_ioctl(fd, req, a[2], &net_res)) return net_res;
      switch (req) {
        case 0x800c6502u:  // SIOCSKEVFILT: the kernel event socket's filter
          if (wifi::enabled() && wifi::set_kev_filter(fd, a[2], &net_res)) return net_res;
          return Sys::ok();
        case 0xc0644e03u: {  // CTLIOCGINFO (struct ctl_info: id, name[96])
          if (!a[2] || !vm::range_in_guest(a[2], 100)) return Sys::fail(d::EFAULT_);
          const char* name = gp<char>(a[2]) + 4;
          uint32_t id = !strncmp(name, "com.apple.network.statistics", 96) ? 2u : 1u;
          memcpy(gp<void>(a[2]), &id, 4);
          return Sys::ok();
        }
        case 0x8004667eu: {  // FIONBIO
          int fd = static_cast<int>(a[0]), on = 0;
          memcpy(&on, gp<void>(a[2]), 4);
          if (kevent::queue_flags(fd, on ? d::O_NONBLOCK_ : 0, d::O_NONBLOCK_) >= 0)
            return Sys::fail(d::ENOTTY_);
          int fl = fcntl(fd, F_GETFL);
          if (fl < 0) return Sys::fail(d::err(errno));
          return host(fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
        }
        case 0x4004667fu:  // FIONREAD
          return host(ioctl(static_cast<int>(a[0]), 0x541B, gp<void>(a[2])));
        case 0x4004667au: {  // FIODTYPE: d_type of a device (sys/conf.h: D_TAPE 1, D_DISK 2, D_TTY 3)
          // As XNU answers: a disk, and the memory devices that act as one (null, zero, full)
          // D_DISK; a terminal D_TTY; another character device 0; a socket EOPNOTSUPP;
          // anything that is no device ENOTTY.
          int fd = static_cast<int>(a[0]);
          struct stat st;
          if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
          int32_t type;
          if (S_ISSOCK(st.st_mode)) return Sys::fail(d::EOPNOTSUPP_);
          if (struct stat img; fd_is_disk(fd, &img)) type = 2;
          else if (!S_ISCHR(st.st_mode) && !S_ISBLK(st.st_mode)) return Sys::fail(d::ENOTTY_);
          else if (S_ISBLK(st.st_mode)) type = 2;
          else {
            unsigned ma = major(st.st_rdev), mi = minor(st.st_rdev);
            if (ma == 1) type = (mi == 3 || mi == 5 || mi == 7) ? 2 : 0;  // null, zero, full
            else if (ma == 4 || ma == 5 || (ma >= 136 && ma <= 143)) type = 3;  // tty, console, pts
            else type = 0;
          }
          if (!a[2] || !vm::range_in_guest(a[2], 4)) return Sys::fail(d::EFAULT_);
          memcpy(gp<void>(a[2]), &type, 4);
          return Sys::ok();
        }
        case 0x20006601u:  // FIOCLEX
          return host(fcntl(static_cast<int>(a[0]), F_SETFD, FD_CLOEXEC));
        case 0x20006602u:  // FIONCLEX
          return host(fcntl(static_cast<int>(a[0]), F_SETFD, 0));
        case 0x40046501u:  // SIOCGKEVID: the id of the last event
          if (a[2]) memset(gp<void>(a[2]), 0, 4);
          return Sys::ok();
      }
      if (struct stat img; (static_cast<uint32_t>(a[1]) & 0xff00) == ('d' << 8) &&
                           fd_is_disk(static_cast<int>(a[0]), &img)) {
        // <sys/disk.h>: the disk has 4096-byte blocks.
        constexpr uint32_t kBlock = 4096;
        switch (static_cast<uint32_t>(a[1])) {
          case 0x40046418u:  // DKIOCGETBLOCKSIZE
          case 0x4004644du:  // DKIOCGETPHYSICALBLOCKSIZE
            memcpy(gp<void>(a[2]), &kBlock, 4);
            return Sys::ok();
          case 0x40086419u: {  // DKIOCGETBLOCKCOUNT
            uint64_t count = static_cast<uint64_t>(img.st_size) / kBlock;
            memcpy(gp<void>(a[2]), &count, 8);
            return Sys::ok();
          }
          case 0x20006416u:  // DKIOCSYNCHRONIZECACHE
            return host(fsync(static_cast<int>(a[0])));
          case 0x4004644cu: {  // DKIOCGETFEATURES: DK_FEATURE_UNMAP
            uint32_t features = 0x10;
            memcpy(gp<void>(a[2]), &features, 4);
            return Sys::ok();
          }
          case 0x4004644fu: {  // DKIOCISSOLIDSTATE
            uint32_t yes = 1;
            memcpy(gp<void>(a[2]), &yes, 4);
            return Sys::ok();
          }
          case 0x8010641fu: {  // DKIOCUNMAP(dk_unmap_t: extents*, count): the blocks read as zeros
            uint64_t extents;
            uint32_t count;
            memcpy(&extents, gp<void>(a[2]), 8);
            memcpy(&count, gp<uint8_t>(a[2]) + 8, 4);
            for (uint32_t k = 0; k < count; ++k) {
              uint64_t ext[2];  // offset, length
              memcpy(ext, gp<uint8_t>(extents) + 16ull * k, 16);
              if (fallocate(static_cast<int>(a[0]), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            static_cast<off_t>(ext[0]), static_cast<off_t>(ext[1])) != 0)
                return Sys::fail(d::err(errno));
            }
            return Sys::ok();
          }
        }
      }
      ILOG(kMissing, "ioctl %#llx", (unsigned long long)a[1]);
      return Sys::fail(d::ENOTTY_);
    }

    case B_mmap: return do_mmap(a);
    case B_munmap: {
      // A length of nothing is EINVAL, as an address off a page is: XNU unmaps no empty range.
      uint64_t addr = a[0], len = vm::round_up(a[1]);
      if (!a[1] || (addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
      vm::release(addr, len);
      return Sys::ok();
    }
    case B_mprotect: {
      uint64_t addr = vm::round_down(a[0]), len = vm::round_up(a[0] + a[1] - addr);
      if (!vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
      int prot = linux_prot(a[2]);
      if (prot & PROT_WRITE) vm::note_ro_cache_write(addr, len);
      memobj::on_protect(addr, len, prot);
      return host(mprotect(reinterpret_cast<void*>(addr), len, prot));
    }
    case B_mincore: {
      // mincore(addr, len, vec): a byte per (16 KiB) page: MINCORE_INCORE (1) when the page
      // is in memory (any of the host's pages in it: touching one faults the guest's page).
      // As XNU (tests/abi/mincore.c): no address is refused, not even one no process can
      // have; a page nothing is mapped at reads as MINCORE_ANONYMOUS (0x80) alone.
      // (libsqlite3 checks callers' function pointers this way before it calls them.)
      // A range whose end wraps, by its length or by the end's rounding to a page, is
      // EINVAL; a vector that cannot be written is EFAULT, wherever the range is.
      if (!a[1]) return Sys::ok();
      uint64_t end = a[0] + a[1];
      uint64_t lo = vm::round_down(a[0]), hi = vm::round_up(end);
      if (end < a[0] || hi < end) return Sys::fail(d::EINVAL_);
      uint64_t pages = (hi - lo) / vm::kPage;
      // The bytes go out as XNU's copyout would write them: memory of the guest's that is
      // not there, or not writable, is the caller's EFAULT and no fault of ikernel's (a
      // copy-on-write snapshot is write-protected until written: memobj::prepare_write).
      auto copy_out = [](uint64_t dst, const uint8_t* src, size_t n) {
        if (!vm::range_in_guest(dst, n)) return false;
        iovec local{const_cast<uint8_t*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
        auto write = [&] { return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n); };
        return write() || (memobj::prepare_write(dst, n) && write());
      };
      uint8_t out[256];
      size_t filled = 0;
      uint64_t written = 0;
      long host_page = sysconf(_SC_PAGESIZE);
      uint64_t per = vm::kPage / static_cast<uint64_t>(host_page);  // host pages in a guest page
      for (uint64_t i = 0; i < pages; ++i) {
        unsigned char hv[16] = {};
        bool in = false, mapped = false;
        // The allocator says whether the guest has anything there (the host has the whole of
        // the guest's address space reserved, so it knows no hole).
        // Each page by itself: a range may begin inside the guest's space and end past it.
        uint64_t page = lo + i * vm::kPage;
        if (per <= sizeof hv && vm::range_in_guest(page, vm::kPage) && !vm::is_free(page, vm::kPage)) {
          // The host refuses a range with a hole in it: one of its pages at a time.
          for (uint64_t k = 0; k < per; ++k) {
            void* at = reinterpret_cast<void*>(page + k * static_cast<uint64_t>(host_page));
            if (::mincore(at, static_cast<size_t>(host_page), hv + k) == 0) {
              mapped = true;
              in |= hv[k] & 1;
            }
          }
        }
        out[filled++] = mapped ? (in ? 1 : 0) : 0x80;
        if (filled == sizeof out || i + 1 == pages) {
          if (!copy_out(a[2] + written, out, filled)) return Sys::fail(d::EFAULT_);
          written += filled;
          filled = 0;
        }
      }
      return Sys::ok();
    }
    case B_madvise: {
      // MADV_ZERO (11): every guest page the range touches reads as zeroes afterwards, or the
      // call fails and malloc and WebKit clear the memory themselves. WebKit asks whether the
      // kernel knows this advice by giving it for a page it mapped PROT_NONE.
      if (a[2] == 11 && a[1]) {
        if (!vm::range_in_guest(a[0], a[1])) return Sys::fail(d::EINVAL_);
        const uint64_t lo = vm::round_down(a[0]);
        switch (memobj::zero(lo, vm::round_up(a[0] + a[1]) - lo)) {
          case 0: break;
          case 2: return Sys::fail(d::EPERM_);    // KERN_PROTECTION_FAILURE
          case 6: return Sys::fail(d::ENOMEM_);   // KERN_RESOURCE_SHORTAGE
          case 8: return Sys::fail(d::ENOTSUP_);  // KERN_NO_ACCESS
          default: return Sys::fail(d::EINVAL_);  // KERN_INVALID_ADDRESS
        }
      }
      // MADV_FREE (5), MADV_FREE_REUSABLE (7): the contents are not needed any more (how
      // malloc gives freed pages back). Linux's MADV_FREE is the same promise: the pages
      // are dropped when memory is short, and a write before that keeps them. It takes
      // private anonymous memory only, which is the only kind this is safe for.
      if ((a[2] == 5 || a[2] == 7) && a[1] && vm::range_in_guest(a[0], a[1])) {
        uint64_t plo = (a[0] + 4095) & ~4095ull, phi = (a[0] + a[1]) & ~4095ull;
        if (plo < phi) madvise(reinterpret_cast<void*>(plo), phi - plo, 8 /*MADV_FREE*/);
      }
      return Sys::ok();
    }
    case B_minherit: return Sys::ok();
    case B_mlock: case B_munlock: return Sys::ok();
    case B_msync: return host(msync(reinterpret_cast<void*>(a[0]), a[1], MS_SYNC));

    case B_getpid: return Sys::ok(static_cast<uint64_t>(proc::self_pid()));
    case B_getppid: return proc::getppid();
    case B_posix_spawn: return proc::posix_spawn(c, a);
    case B_execve: return proc::execve(c, a);
    case B_fork: return proc::fork();
    case B_wait4: case B_wait4_nocancel: return proc::wait4(c, a);
    case B_pid_suspend: return proc::suspend_resume(static_cast<int32_t>(a[0]), true);
    case B_pid_resume: return proc::suspend_resume(static_cast<int32_t>(a[0]), false);
    case B_getuid: return Sys::ok(proc::cred().ruid);
    case B_geteuid: return Sys::ok(proc::cred().euid);
    case B_getgid: return Sys::ok(proc::cred().rgid);
    case B_getegid: return Sys::ok(proc::cred().egid);
    case B_issetugid: return Sys::ok(proc::issetugid() ? 1 : 0);
    case B_thread_selfid: return Sys::ok(static_cast<uint64_t>(gettid()));
    case B_getentropy: return getrandom(gp<void>(a[0]), a[1], 0) < 0 ? Sys::fail(d::EIO_) : Sys::ok();
    case B_getitimer:
    case B_setitimer: {
      // Darwin arm64 timeval has 32-bit microseconds followed by padding.
      // Linux arm64 uses the whole word. Never treat guest padding as time.
      struct Time { int64_t sec; int32_t usec; int32_t pad; };
      struct Timer { Time interval, value; };
      static_assert(sizeof(Timer) == 32);
      // XNU's selector is unsigned, so a negative one is out of range too.
      const uint32_t which = static_cast<uint32_t>(a[0]);
      if (which > ITIMER_PROF) return Sys::fail(d::EINVAL_);
      // One host process per guest process. The signal bridge maps ALRM, VTALRM and PROF.
      // XNU's order: copy the new value in, copy the old one out, then check the new one
      // and only then arm. A fault or a bad value leaves the timer as it was, and
      // setitimer(which, NULL, old) queries without disarming.
      const uint64_t in = n == B_setitimer ? a[1] : 0;
      const uint64_t out = n == B_getitimer ? a[1] : a[2];
      if (n == B_getitimer && !out) return Sys::fail(d::EFAULT_);
      Timer next{};
      if (in && !copy_in(&next, in, sizeof next)) return Sys::fail(d::EFAULT_);
      if (out) {
        itimerval old{};
        if (getitimer(static_cast<int>(which), &old) < 0) return host(-1);
        Timer t = {{old.it_interval.tv_sec, static_cast<int32_t>(old.it_interval.tv_usec), 0},
                   {old.it_value.tv_sec, static_cast<int32_t>(old.it_value.tv_usec), 0}};
        if (!copy_out(out, &t, sizeof t)) return Sys::fail(d::EFAULT_);
      }
      if (!in) return Sys::ok();
      // XNU's itimerfix: at most 100000000 seconds, microseconds below one second.
      auto valid = [](const Time& v) {
        return v.sec >= 0 && v.sec <= 100000000 && v.usec >= 0 && v.usec < 1000000;
      };
      if (!valid(next.value) || !valid(next.interval)) return Sys::fail(d::EINVAL_);
      itimerval host_next{{next.interval.sec, next.interval.usec}, {next.value.sec, next.value.usec}};
      if (setitimer(static_cast<int>(which), &host_next, nullptr) < 0) return host(-1);
      return Sys::ok();
    }
    case B_gettimeofday: {
      struct timeval tv;
      gettimeofday(&tv, nullptr);
      if (a[0]) {
        int64_t v[2] = {tv.tv_sec, tv.tv_usec};
        memcpy(gp<uint8_t>(a[0]), v, 16);
      }
      if (a[2]) {
        uint64_t t = commpage::absolute_time();
        memcpy(gp<uint8_t>(a[2]), &t, 8);
      }
      return Sys::ok(0, 0);
    }
    case B_getrlimit: case B_setrlimit: {
      int r = rlimit_resource(a[0]);
      if (r < 0) return Sys::fail(d::EINVAL_);
      struct rlimit rl;
      // Keep the host's RLIMIT_NOFILE intact: ikernel places internal descriptors (log,
      // inert control sockets, fileports) at high numbers (>= 900, 2000+), and lowering
      // the hard limit in an unprivileged process would permanently break them.
      static std::atomic<uint64_t> g_nofile_cur{~0ull}, g_nofile_max{~0ull};
      // No limit is RLIM_INFINITY on both sides, which Darwin spells INT64_MAX and Linux
      // ~0: as Linux's, a guest reads a limit of -1 (V8 CHECKs RLIMIT_DATA's is not).
      constexpr uint64_t kDarwinInfinity = 0x7fffffffffffffffull;
      if (n == B_setrlimit) {
        memcpy(&rl, gp<uint8_t>(a[1]), 16);
        if (r == RLIMIT_NOFILE) {  // kept as the guest gave them
          g_nofile_cur.store(rl.rlim_cur, std::memory_order_relaxed);
          g_nofile_max.store(rl.rlim_max, std::memory_order_relaxed);
          return Sys::ok();
        }
        if (rl.rlim_cur >= kDarwinInfinity) rl.rlim_cur = RLIM_INFINITY;
        if (rl.rlim_max >= kDarwinInfinity) rl.rlim_max = RLIM_INFINITY;
        setrlimit(r, &rl);  // best effort
        return Sys::ok();
      }
      if (r == RLIMIT_NOFILE) {
        uint64_t cur = g_nofile_cur.load(std::memory_order_relaxed);
        if (cur != ~0ull) {
          rl.rlim_cur = cur;
          rl.rlim_max = g_nofile_max.load(std::memory_order_relaxed);
          memcpy(gp<uint8_t>(a[1]), &rl, 16);
          return Sys::ok();
        }
      }
      if (getrlimit(r, &rl) != 0) return Sys::fail(d::err(errno));
      if (rl.rlim_cur >= kDarwinInfinity) rl.rlim_cur = kDarwinInfinity;
      if (rl.rlim_max >= kDarwinInfinity) rl.rlim_max = kDarwinInfinity;
      memcpy(gp<uint8_t>(a[1]), &rl, 16);
      return Sys::ok();
    }
    case B_sigsuspend: case B_sigsuspend_nocancel: {
      int err = guest_sigsuspend(c.th, static_cast<uint32_t>(a[0]));
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigaction: {
      int err = guest_sigaction(static_cast<int>(a[0]), a[1], a[2]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigprocmask: case B___pthread_sigmask: {
      int err = guest_sigprocmask(c.th, static_cast<int>(a[0]), a[1], a[2]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_quotactl: {
      // (path, cmd, id, addr): no volume here keeps quotas (APFS has none): ENOTSUP once the
      // path is found.
      if (!a[0]) return Sys::fail(d::EFAULT_);
      char host_path[path::kMax], guest_path[path::kMax];
      if (int e = path::resolve(gp<char>(a[0]), true, host_path, guest_path)) return Sys::fail(e);
      struct stat st;
      if (stat(host_path, &st) != 0) return Sys::fail(d::err(errno));
      return Sys::fail(d::ENOTSUP_);
    }
    case B___disable_threadsignal:
      guest_disable_threadsignal(c.th);
      return Sys::ok();
    case B_sigaltstack: {
      int err = guest_sigaltstack(c.th, a[0], a[1]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B___sigwait: case B___sigwait_nocancel: {
      int err = guest_sigwait(c.th, a[0], a[1]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sendfile: {
      off_t sent = 0;
      Sys r = send_file(a, &sent);
      if (sent) transfer(static_cast<int>(a[1]), true, Sys::ok(static_cast<uint64_t>(sent)));
      if (a[3]) copy_out(a[3], &sent, sizeof sent);  // XNU does not say where it could not be written
      return r;
    }
    case B_kill: return proc::kill(c, a);
    case B___pthread_kill:
      if (c.th && static_cast<uint32_t>(a[0]) == c.th->thread_port) {
        int e = guest_signal_self(c.th, static_cast<int>(a[1]), c.uc);
        return e ? Sys::fail(e) : Sys::ok();
      }
      ILOG(kMissing, "%s(%llu, %llu)", bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1]);
      return Sys::ok();

    case B_map_with_linking_np:
      // dyld's pager, which maps an image's pages with their chained fixups applied as they
      // are read in. There is none here: while dyld starts the program it is told the call
      // does not exist (ENOSYS), and maps and fixes the images up itself; EINVAL instead makes
      // it fail the image (libmalloc then aborted in every process at boot). Once dyld has
      // said it is done (DYLD_VM_END_MWL, mach/dyld_pager.h, below) XNU refuses the call
      // with EINVAL, and so does this (tests/abi/maplink).
      if (g_mwl_done) return Sys::fail(d::EINVAL_);
      return Sys::fail(d::ENOSYS_);
    case B_shared_region_check_np:
      // -1 (DYLD_VM_END_MWL): dyld is done with map_with_linking_np.
      if (a[0] == ~0ull) {
        g_mwl_done = true;
        return Sys::ok();
      }
      if (!vm::range_in_guest(a[0], 8)) return Sys::fail(d::EFAULT_);
      memcpy(gp<uint8_t>(a[0]), &loader::g_cache.base, 8);
      return Sys::ok();
    case B_csops: case B_csops_audittoken: return csops(c, a);
    case B_ptrace:
      // PT_DENY_ATTACH (31): no debugger is attached; accept cleanly.
      return a[0] == 31 ? Sys::ok() : Sys::fail(d::EPERM_);
    case B___mac_syscall: {
      const char* policy = gstr(a[0]);
      uint32_t call = static_cast<uint32_t>(a[1]);
      if (policy && strcmp(policy, "AMFI") == 0 && call == 90) {
        // amfi_check_dyld_policy_self: allow everything (paths, interposing, printing).
        struct { uint64_t in; uint64_t out_ptr; } args;
        memcpy(&args, gp<uint8_t>(a[2]), 16);
        uint64_t out = 0x3FF;
        if (args.out_ptr) memcpy(gp<uint8_t>(args.out_ptr), &out, 8);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "AMFI") == 0 && call == 102) {
        // amfi_launch_constraint_matches_process(audit token, lwcr, size, result): every
        // process satisfies every constraint. The result (0x404 bytes) starts with the code,
        // 0 for a match.
        uint64_t result;
        memcpy(&result, gp<uint8_t>(a[2]) + 0x30, 8);
        if (!vm::range_in_guest(result, 4)) return Sys::fail(d::EFAULT_);
        memset(gp<uint8_t>(result), 0, 4);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 4) {
        // sandbox_container_path_for_pid / _for_audit_token: {pid, pidversion, buffer, size,
        // is_audit_token}. Real XNU returns ENOTSUP when the process has no container, and
        // writes the container path + returns 0 when it does.
        uint64_t args[4];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (args[3] && !vm::range_in_guest(args[2], args[3])) return Sys::fail(d::EFAULT_);
        char cpath[512];
        if (!proc::container_of_pid(static_cast<int32_t>(args[0]), cpath, sizeof cpath))
          return Sys::fail(d::ENOTSUP_);
        size_t need = strlen(cpath) + 1;
        if (args[3] < need) return Sys::fail(d::ENOMEM_);
        memcpy(gp<char>(args[2]), cpath, need);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 0x42) {
        // sandbox_set_container_path_for_audit_token: {pid, pidversion, path_ptr}.
        uint64_t args[3];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (args[2] && vm::range_in_guest(args[2], 1))
          proc::set_container(static_cast<int32_t>(args[0]), gstr(args[2]));
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && (call == 0 || call == 1 || call == 0x1e)) {
        // sandbox_apply_bytecode, sandbox_init_with_parameters, sandbox_init_from_pid: the
        // process enters a sandbox. The profile is not evaluated (nothing is denied).
        proc::set_sandboxed();
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 2) {
        // sandbox_check: {result*, pid, operation, type, ...}. The answer goes to result
        // (the caller presets 0): nonzero for "denied", or, with no operation, for "is
        // sandboxed".
        uint64_t args[3];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (!vm::range_in_guest(args[0], 8)) return Sys::fail(d::EFAULT_);
        uint64_t result = !args[2] && proc::sandboxed(static_cast<int32_t>(args[1]));
        memcpy(gp<uint8_t>(args[0]), &result, 8);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 0x105) {
        // rootless_set_storage_class: {int64_t fd, const char* storage_class}. Writes the
        // com.apple.rootless extended attribute checked by rootless_check_datavault_flag.
        uint64_t args[2];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        int fd = static_cast<int>(args[0]);
        if (!args[1]) return Sys::fail(d::EINVAL_);
        const char* sc = gstr(args[1]);
        int r = fsetxattr(fd, "user.com.apple.rootless", sc, strlen(sc), 0);
        if (r < 0 && errno != ENOTSUP && errno != EOPNOTSUPP) return Sys::fail(d::err(errno));
        return Sys::ok();
      }
      // The token format is ikernel's own, shared by issue and consume below.
      constexpr char prefix[] =
          "0000000000000000000000000000000000000000000000000000000000000000;"
          "00;00000000;00000000;00000000;000000000000001a;";
      constexpr char container_class[] = "com.apple.sandbox.container";
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 5) {
        // SYSCALL_EXTENSION_ISSUE: {ext_class, type, subject, flags, out_buf, pid, pidversion}.
        // Callers (notably secinitd via sandbox_extension_issue_file_to_process) expect a
        // non-empty NUL-terminated token written into out_buf (libsystem_sandbox allocates 0x3ff0).
        uint64_t args[7];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        const char* cls = args[0] ? gstr(args[0]) : "com.apple.app-sandbox.read-write";
        const char* subj = args[2] ? gstr(args[2]) : "";
        char tok[2048];
        int n = snprintf(tok, sizeof tok, "%s%s;01;0;%s", prefix, cls, subj);
        size_t len = (n > 0 && static_cast<size_t>(n) < sizeof tok) ? static_cast<size_t>(n) + 1
                                                                    : sizeof tok;
        tok[len - 1] = '\0';
        if (!copy_out(args[4], tok, len)) return Sys::fail(d::EFAULT_);
        // macOS secinitd issues this class to a specific pid after spawn. Its HOME is
        // still the user's home. A file extension alone does not make a container.
        if (n > 0 && static_cast<size_t>(n) < sizeof tok && !strcmp(cls, container_class))
          proc::issue_container(static_cast<int32_t>(args[5]), subj);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 6) {
        // SYSCALL_EXTENSION_CONSUME: {token, token_len, int64_t* handle_out}.
        uint64_t args[3];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (args[2]) {
          static std::atomic<int64_t> next_ext_handle{1};
          int64_t h = next_ext_handle.fetch_add(1, std::memory_order_relaxed);
          if (!copy_out(args[2], &h, sizeof h)) return Sys::fail(d::EFAULT_);
        }
        // The length includes the trailing NUL. Match the exact class and the path
        // previously issued to this process before publishing it to call 4.
        char tok[2048];
        constexpr char suffix[] = ";01;0;";
        constexpr size_t off = sizeof prefix + sizeof container_class + sizeof suffix - 3;
        if (args[1] > off && args[1] <= sizeof tok && copy_in(tok, args[0], args[1]) &&
            !memcmp(tok, prefix, sizeof prefix - 1) &&
            !memcmp(tok + sizeof prefix - 1, container_class, sizeof container_class - 1) &&
            !memcmp(tok + off - (sizeof suffix - 1), suffix, sizeof suffix - 1) &&
            memchr(tok + off, 0, args[1] - off) == tok + args[1] - 1)
          proc::consume_container(tok + off);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0) return Sys::ok();
      if (policy && strcmp(policy, "Quarantine") == 0) {
        if (call == 87) return Sys::ok();  // qtn_proc_apply_to_self
        // macOS xpcproxy sets up process responsibility here. Like call 87 this
        // is a setter, not a query for an existing quarantine attribute.
        if (call == 181) return Sys::ok();
        return Sys::fail(d::ENOATTR_);     // no quarantine attribute on proc/file
      }
      ILOG(kMissing, "__mac_syscall %s %u", policy ? policy : "?", call);
      return Sys::fail(d::ENOSYS_);
    }
    case B_sysctl: return sysctl(c, a);
    case B_sysctlbyname: return sysctlbyname(c, a);
    case B_bsdthread_register: {
      threads::g_reg.thread_start = a[0];
      threads::g_reg.wqthread = a[1];
      threads::g_reg.pthread_size = a[2];
      if (a[3] && a[4] >= 56) {
        uint8_t* data = gp<uint8_t>(a[3]);
        memcpy(&threads::g_reg.dispatch_queue_offset, data + 8, 8);
        memcpy(&threads::g_reg.tsd_offset, data + 24, 4);
        memcpy(&threads::g_reg.mach_thread_self_offset, data + 32, 4);
        // main_qos: the main thread's QoS as a pthread priority. A thread without one is
        // given the legacy class when it registers (qos_class_main() is then
        // QOS_CLASS_DEFAULT, never unspecified). XNU starts an app's main thread at
        // user-interactive instead; spawn's process type is not kept here to tell.
        uint64_t main_qos = 1u << (8 + 4 - 1) | 0xff, hint = 0x16f000000ull;
        memcpy(data + 16, &main_qos, 8);
        // Darwin's packed registration data places the 64-bit hint right
        // after mach_thread_self_offset. See iDroid #4779 and the
        // pthread_defaults ABI test. The XNU default is first-fit on psynch.
        uint32_t policy = 0;
        memcpy(data + 36, &hint, 8);
        memcpy(data + 44, &policy, 4);
      }
      // FINEPRIO | BSDTHREADCTL | SETSELF | QOS_MAINTENANCE | DISPATCHFUNC | KEVENT |
      // QOS_DEFAULT (no WORKLOOP: libdispatch then delivers events with kevent threads)
      return Sys::ok(0x400000DF);  // + WORKLOOP
    }
    case B_kqueue: return kevent::kqueue_create();
    case B_guarded_kqueue_np: return kevent::kqueue_create();  // (guard*, guardflags)
    case B_kevent: return kevent::kevent(c, 363, a);
    case B_kevent64: return kevent::kevent(c, 369, a);
    case B_kevent_qos: return kevent::kevent(c, 374, a);
    case B_kevent_id: return kevent::kevent(c, 375, a);
    case B_kqueue_workloop_ctl: return kevent::workloop_ctl(a);
    case B_bsdthread_create: return threads::bsdthread_create(c, a);
    case B_bsdthread_terminate: return threads::bsdthread_terminate(c, a);
    case B_workq_open: return Sys::ok();
    case B_workq_kernreturn: return threads::workq_kernreturn(c, a);
    case B_bsdthread_ctl: return Sys::ok();
    case B___semwait_signal: case B___semwait_signal_nocancel: {
      // (cond_sem, mutex_sem, timeout, relative, tv_sec, tv_nsec): nanosleep and the
      // legacy condition variables.
      uint32_t cond = static_cast<uint32_t>(a[0]), mutex = static_cast<uint32_t>(a[1]);
      if (mutex) ipc::semaphore_signal(mutex, false);
      int64_t ns = -1;
      if (a[2]) {
        int64_t sec = static_cast<int64_t>(a[4]), nsec = static_cast<int64_t>(a[5]);
        if (sec < 0) sec = 0;
        if (nsec < 0) nsec = 0;
        if (sec > INT64_MAX / 1000000000ll - 1) ns = INT64_MAX;
        else {
          int64_t s = sec * 1000000000ll;
          ns = nsec > INT64_MAX - s ? INT64_MAX : s + nsec;
        }
      }
      if (cond) {
        uint64_t kr = ipc::semaphore_wait(cond, ns);
        if (kr == 0) return Sys::ok();
        if (kr == 49) return Sys::fail(d::ETIMEDOUT_);
        // KERN_ABORTED: a signal ended the wait, which XNU reports as EINTR; a
        // destroyed semaphore is EINVAL.
        return Sys::fail(kr == 14 ? d::EINTR_ : d::EINVAL_);
      }
      if (ns > 0) {
        struct timespec ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
        if (nanosleep(&ts, nullptr) < 0 && errno == EINTR) return Sys::fail(d::EINTR_);
      }
      return Sys::fail(d::ETIMEDOUT_);
    }
    case B_gettid: {
      // gettid(uid*, gid*): the real ids of the identity the calling thread assumed (settid).
      // A thread that assumed none has none to give: ESRCH, and neither pointer is written, as
      // XNU's gettid (bsd/kern/kern_prot.c). Otherwise each id is copied out. An address that
      // is not the guest's is EFAULT here, on purpose: XNU's suword fails with -1, which its
      // arm64 dispatch takes as ERESTART and runs the call again, so the caller never gets
      // past it; EFAULT lets it go on.
      if (!proc::assumed_identity()) return Sys::fail(d::ESRCH_);
      const proc::Cred& cr = proc::cred();
      if (!copy_out(a[0], &cr.ruid, sizeof cr.ruid) || !copy_out(a[1], &cr.rgid, sizeof cr.rgid))
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case B_psynch_mutexwait: return psynch_mutexwait(a[0]);
    case B_psynch_mutexdrop: return psynch_mutexdrop(a[0]);
    case B_psynch_cvwait: return psynch_cvwait(a);
    case B_psynch_cvsignal: return psynch_cvsignal(a);
    case B_psynch_cvbroad: return psynch_cvwake(a[0], true);
    case B_psynch_cvclrprepost: return Sys::ok(0);
    case B_psynch_rw_rdlock: return psynch_rw_lock(0, a);
    case B_psynch_rw_wrlock: return psynch_rw_lock(1, a);
    case B_psynch_rw_unlock: return psynch_rw_unlock(a);
    case B_ulock_wait: return do_ulock_wait(static_cast<uint32_t>(a[0]), a[1], a[2], a[3] * 1000);
    case B_ulock_wait2: return do_ulock_wait(static_cast<uint32_t>(a[0]), a[1], a[2], a[3]);
    case B_ulock_wake: return do_ulock_wake(static_cast<uint32_t>(a[0]), a[1]);
    case B_mach_eventlink_signal: return eventlink_result(ipc::eventlink_signal(static_cast<uint32_t>(a[0])), 0);
    case B_mach_eventlink_wait_until: return eventlink_wait_trap(a, false);
    case B_mach_eventlink_signal_wait_until: return eventlink_wait_trap(a, true);
    case B_kdebug_trace64: case B_kdebug_trace: case B_kdebug_trace_string: return Sys::ok();
    case B_kdebug_typefilter: return Sys::fail(d::EINVAL_);
    case B_terminate_with_payload: case B_abort_with_payload: {
      // abort_with_payload(reason_namespace, reason_code, payload, size, reason_string, flags)
      uint64_t str = n == B_abort_with_payload ? a[4] : a[5];
      if (n == B_terminate_with_payload && static_cast<int32_t>(a[0]) != proc::self_pid()) {
        // terminate_with_payload(pid, namespace, code, payload, size, reason_string, flags):
        // another process (RunningBoard ending an app or extension): SIGKILL with a reason.
        ILOG(kMissing, "terminate_with_payload: pid %d ends pid %d: %s", proc::self_pid(),
             static_cast<int32_t>(a[0]), str ? gstr(str) : "");
        const uint64_t k[3] = {a[0], 9, 0};
        return proc::kill(c, k);
      }
      logf("ikernel: %s (pid %d %s) namespace %llu code %#llx: %s", bsd_name(n), proc::self_pid(), g_exe_path,
           (unsigned long long)a[n == B_abort_with_payload ? 0 : 1],
           (unsigned long long)a[n == B_abort_with_payload ? 1 : 2], str ? gstr(str) : "");
      log_guest_frames(c.x()[29]);
      log_crash_messages();
      crashreport::write_reason(a[n == B_abort_with_payload ? 0 : 1], a[n == B_abort_with_payload ? 1 : 2],
                                a[n == B_abort_with_payload ? 5 : 6], str, c.uc);
      proc::on_exit(6);
      _exit(134);
    }
    case B_fsgetpath:
    case B_fsgetpath_ext: {
      // fsgetpath(buf, size, fsid_t*, objid) / fsgetpath_ext(buf, size, fsid_t*, objid, flags)
      uint32_t fsid[2];
      memcpy(fsid, gp<uint8_t>(a[2]), 8);
      char cached[path::kMax];
      const char* known = loader::known_path(fsid[0], a[3]);
      if (!known && lookup_inode_path(static_cast<int32_t>(fsid[0]), a[3], cached, sizeof cached)) {
        char hp[path::kMax];
        struct stat st;
        if (path::resolve(cached, false, hp) == 0 && lstat(hp, &st) == 0 &&
            volume_dev(hp) == static_cast<int32_t>(fsid[0]) &&
            static_cast<uint64_t>(st.st_ino) == a[3]) {
          known = cached;
        }
      }
      // Object 2 is a volume's root directory (Foundation finds the volume of a file
      // this way before replacing it atomically).
      if (!known && a[3] == 2) known = mount_point(static_cast<int32_t>(fsid[0]));
      if (!known) {
        ILOG(kMissing, "fsgetpath dev %#x ino %llu", fsid[0], (unsigned long long)a[3]);
        return Sys::fail(d::ENOENT_);
      }
      size_t len = strlen(known) + 1;
      if (len > a[1]) return Sys::fail(d::ENOSPC_);
      memcpy(gp<char>(a[0]), known, len);
      return Sys::ok(len);
    }
    case B_crossarch_trap: return Sys::fail(d::ENOTSUP_);
    case B_fsctl: case B_ffsctl: {
      // (path or fd, request, data, options): file-system private requests (APFS 'J'
      // group, ...). Reads answer zeroes: no snapshot, sealed state or device status.
      uint32_t req = static_cast<uint32_t>(a[1]);
      uint32_t len = (req >> 16) & 0x1FFF;
      ILOG(kMissing, "%s request %#x ('%c' %u, %u bytes): zeroes", bsd_name(n), req,
           static_cast<char>((req >> 8) & 0xFF), req & 0xFF, len);
      if ((req & 0x40000000u) && a[2] && len) memset(gp<uint8_t>(a[2]), 0, len);
      return Sys::ok();
    }
    case B_proc_info: return proc_info(c, a);
    case B_proc_info_extended_id: return proc_info_extended_id(c, a);
    default: {
      Sys r;
      if (net_call(n, a, &r)) {
        switch (n) {
          case B_sendto: case B_sendto_nocancel:
            return transfer(a[0], true, r, a[4], a[5]);
          case B_sendmsg: case B_sendmsg_nocancel:
            return transfer(a[0], true, r);
          case B_recvfrom: case B_recvfrom_nocancel: {
            if (a[3] & 2) return r;  // MSG_PEEK
            uint64_t plen = (a[4] && a[5] && vm::range_in_guest(a[5], 4)) ? *gp<uint32_t>(a[5]) : 0;
            return transfer(a[0], false, r, a[4], plen);
          }
          case B_recvmsg: case B_recvmsg_nocancel:
            return (a[2] & 2) ? r : transfer(a[0], false, r);
          default: return r;
        }
      }
      if (fs_call(c, n, a, &r)) return r;
      if (misc_call(c, n, a, &r)) return r;
      ILOG(kMissing, "bsd %s (%d)", bsd_name(n), n);
      return Sys::fail(d::ENOSYS_);
    }
  }
}

}  // namespace idroid::trap
