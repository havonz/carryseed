// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the kernel's locks (built for Android, run on the device): shm::Lock,
// mutual exclusion across processes and recovery of a lock whose owner was killed while
// holding it, and fcntl's advisory locks, whose owner a query reports as a guest pid.
//   scripts/test-host.sh
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <ctime>

#include <sys/mman.h>

#include "../../kernel/bsd_lock.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
namespace commpage {
uint64_t absolute_time() { return 0; }
}  // namespace commpage
// The guest's memory (bsd_sysctl.cpp in ikernel): here the test's own, in the guest's range.
namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!vm::range_in_guest(src, n)) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!vm::range_in_guest(dst, n)) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap
}  // namespace idroid

using namespace idroid;

struct Shared {
  shm::Lock lock;
  uint64_t counter;
  std::atomic<uint32_t> held;
};

static double now() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

// Darwin's struct flock, as a guest passes it: the ABI the kernel converts.
struct DFlock {
  int64_t start, len;
  int32_t pid;
  int16_t type, whence;
};
enum : int16_t { kRead = 1, kUnlock = 2, kWrite = 3 };
enum : int { kGetlk = 7, kSetlk = 8, kOfdSetlk = 90, kOfdGetlk = 92 };

static DFlock* g_lock_buf;  // a page in the guest's address range

// Runs one of fcntl's lock commands on a Darwin struct flock in guest memory.
static trap::Sys guest_lock(int fd, int cmd, DFlock& df) {
  memcpy(g_lock_buf, &df, sizeof df);
  trap::Sys r = trap::do_fcntl_lock(fd, cmd, reinterpret_cast<uint64_t>(g_lock_buf));
  memcpy(&df, g_lock_buf, sizeof df);
  return r;
}

// What a query found: type, owner pid and range. A query that finds nothing reports
// only F_UNLCK; the other fields are not defined then.
struct Found {
  int16_t type;
  int32_t pid;
  int64_t start, len;
};

static pid_t forked_child();

// Asks a query in a child process - another guest process - and checks its answer.
// `path` opens the child its own descriptor (its own open file description), for an
// OFD lock, which a query from the holder's own description does not see.
static void check_query(const char* what, const char* path, int fd, int cmd, DFlock df,
                        Found want, int& failures) {
  fflush(stdout);  // a child's flush must not print the parent's buffered lines again
  pid_t c = forked_child();
  if (c == 0) {
    int qfd = path ? open(path, O_RDWR) : fd;
    trap::Sys r = guest_lock(qfd, cmd, df);
    bool ok = r.err == 0 && df.type == want.type;
    if (want.type != kUnlock)
      ok = ok && df.pid == want.pid && df.start == want.start && df.len == want.len;
    printf("%s: %s (err %d, type %d, pid %d, %lld+%lld)\n", what, ok ? "ok" : "FAILED", r.err,
           df.type, df.pid, (long long)df.start, (long long)df.len);
    fflush(stdout);
    _exit(ok ? 0 : 1);
  }
  int st = 0;
  waitpid(c, &st, 0);
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) failures++;
}

// fork(), and in the child what ikernel does after its own (proc.cpp): the lock keeps its
// holder's thread id in a thread-local, which a child would otherwise inherit from its
// parent, and a killed child's lock would look held by the living parent for ever.
static pid_t forked_child() {
  pid_t c = fork();
  if (c == 0) shm::forked();
  return c;
}

int main() {
  shm::init();
  Shared* s = shm::make<Shared>();
  int failures = 0;

  // 1. Eight processes add to a counter under the lock.
  constexpr int kProcs = 8, kRounds = 200000;
  for (int p = 0; p < kProcs; ++p)
    if (forked_child() == 0) {
      for (int i = 0; i < kRounds; ++i) {
        shm::Hold h(s->lock);
        s->counter++;
      }
      _exit(0);
    }
  while (wait(nullptr) > 0) {}
  printf("exclusion: counter %llu of %d\n", (unsigned long long)s->counter, kProcs * kRounds);
  failures += s->counter != static_cast<uint64_t>(kProcs) * kRounds;

  // 2. The owner is killed holding the lock; three lockers wait for it.
  pid_t owner = forked_child();
  if (owner == 0) {
    s->lock.lock();
    s->held.store(1);
    pause();
    _exit(0);
  }
  while (!s->held.load()) usleep(1000);
  s->counter = 0;
  pid_t waiters[3];
  for (pid_t& w : waiters)
    if ((w = forked_child()) == 0) {
      {
        shm::Hold h(s->lock);
        s->counter++;
      }
      _exit(0);
    }
  usleep(300 * 1000);
  printf("while the owner lives: %llu lockers got in\n", (unsigned long long)s->counter);
  failures += s->counter != 0;
  double t = now();
  kill(owner, SIGKILL);  // not reaped yet: a zombie holds nothing either
  for (pid_t w : waiters) {
    int st;
    waitpid(w, &st, 0);
  }
  printf("after the owner is killed: %llu of 3 lockers got in, %.2f s\n", (unsigned long long)s->counter, now() - t);
  failures += s->counter != 3;
  waitpid(owner, nullptr, 0);

  // 3. fcntl's advisory locks: another guest process sees a lock's type, range and
  //    its owner's guest pid, not the host process id Linux reports.
  proc::init_first(1);  // this process is guest pid 1
  void* buf = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kPage, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  g_lock_buf = static_cast<DFlock*>(buf);
  if (buf == MAP_FAILED || !vm::range_in_guest(reinterpret_cast<uint64_t>(buf), sizeof(DFlock))) {
    printf("no guest memory at %p: FAILED\n", buf);
    failures++;
  } else {
    char name[64] = "/tmp/locktestXXXXXX";
    int fd = mkstemp(name);
    if (fd < 0) {  // a phone's shell has no /tmp
      snprintf(name, sizeof name, "/data/local/tmp/locktestXXXXXX");
      fd = mkstemp(name);
    }
    DFlock held{10, 20, 0, kWrite, SEEK_SET};
    if (fd < 0 || guest_lock(fd, kSetlk, held).err) {
      printf("F_SETLK: FAILED\n");
      failures++;
    } else {
      check_query("F_GETLK: a held lock's type, range and owner's guest pid", nullptr, fd,
                  kGetlk, DFlock{0, 0, 0, kRead, SEEK_SET}, {kWrite, 1, 10, 20}, failures);
      // Unlock: the OFD query below must find only its lock.
      DFlock unlocked{0, 0, 0, kUnlock, SEEK_SET};
      guest_lock(fd, kSetlk, unlocked);
      int ofd = open(name, O_RDWR);
      DFlock ofd_held{0, 0, 0, kWrite, SEEK_SET};
      if (guest_lock(ofd, kOfdSetlk, ofd_held).err) {
        printf("F_OFD_SETLK: FAILED\n");
        failures++;
      } else {
        check_query("F_OFD_GETLK: no process named for an OFD lock", name, ofd, kOfdGetlk,
                    DFlock{0, 0, 0, kRead, SEEK_SET}, {kWrite, -1, 0, 0}, failures);
        guest_lock(ofd, kOfdSetlk, unlocked);
      }
      check_query("F_GETLK: no lock when nothing holds one", nullptr, fd, kGetlk,
                  DFlock{0, 0, 0, kRead, SEEK_SET}, {kUnlock, 0, 0, 0}, failures);
      close(ofd);
    }
    if (fd >= 0) {
      close(fd);
      unlink(name);
    }
  }

  // 4. Concurrent near-capacity refills must see spares published by sibling refills
  //    rather than falsely declaring arena exhaustion.
  bool refill_ok = true;
  for (int trial = 0; trial < 8; ++trial) {
    fflush(stdout);
    pid_t runner = forked_child();
    if (runner == 0) {
      shm::init();
      auto* go = static_cast<std::atomic<uint32_t>*>(
          mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
      if (go == MAP_FAILED) _exit(2);
      go->store(0, std::memory_order_relaxed);
      // Reserve all but 4096 bytes (4 x 1024-byte blocks) of the 8 GiB virtual arena.
      void* pad = shm::alloc((8ull << 30) - 8192 - 16);
      if (!pad) _exit(2);
      pid_t racers[4];
      for (int i = 0; i < 4; ++i) {
        if ((racers[i] = forked_child()) == 0) {
          while (!go->load(std::memory_order_acquire)) {}
          void* p = shm::alloc(512);  // 1024-byte class (batch=4)
          if (!p) _exit(1);
          static_cast<volatile uint8_t*>(p)[0] = 0x5a;
          _exit(0);
        }
      }
      go->store(1, std::memory_order_release);
      int ok_children = 0;
      for (pid_t r : racers) {
        int st = 0;
        waitpid(r, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) ok_children++;
      }
      munmap(go, 4096);
      _exit(ok_children == 4 ? 0 : 1);
    }
    int st = 0;
    waitpid(runner, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) refill_ok = false;
  }
  if (!refill_ok) failures++;
  printf("near-capacity concurrent refill: %s\n", refill_ok ? "ok" : "FAILED");

  // 5. And the lock works afterwards.
  s->lock.lock();
  s->lock.unlock();

  // 5. Core macOS and iOS daemons are protected from memory-pressure shedding.
  const char* must_protect[] = {
      "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer",
      "/usr/libexec/hidd",
      "/usr/libexec/opendirectoryd",
      "/usr/libexec/diskarbitrationd",
      "/System/Library/CoreServices/logind",
      "/System/Library/CoreServices/iconservicesd",
      "/System/Library/CoreServices/launchservicesd",
      "/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/CarbonCore.framework/Versions/A/Support/coreservicesd",
      "/usr/libexec/secinitd",
      "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd",
      "/usr/libexec/amfid",
      "/usr/libexec/pboard",
      "/usr/libexec/xpcproxy",
      "/usr/sbin/coreaudiod",
      "/usr/libexec/idroid-dns",
  };
  for (const char* p : must_protect) {
    if (!proc::is_protected_daemon(p)) {
      printf("protected_daemon(%s): FAILED (expected true)\n", p);
      failures++;
    }
  }
  const char* may_shed[] = {
      nullptr,
      "",
      "/usr/libexec/some_noncore_helper",
      "/System/Library/PrivateFrameworks/Foo.framework/XPCServices/bar",
  };
  for (const char* p : may_shed) {
    if (proc::is_protected_daemon(p)) {
      printf("protected_daemon(%s): FAILED (expected false)\n", p ? p : "null");
      failures++;
    }
  }

  // A foreground WKWebView and its helpers do not share a jetsam priority.
  for (const char* path : {
           "/System/Library/ExtensionKit/Extensions/WebContentExtension.appex/com.apple.WebKit.WebContent",
           "/System/Library/ExtensionKit/Extensions/WebContentEnhancedSecurityExtension.appex/com.apple.WebKit.WebContent.EnhancedSecurity",
           "/System/Library/ExtensionKit/Extensions/NetworkingExtension.appex/com.apple.WebKit.Networking",
           "/System/Library/ExtensionKit/Extensions/GPUExtension.appex/com.apple.WebKit.GPU"}) {
    for (int pct : {20, 19, 12, 11, 6, 5}) {
      if (proc::pressure_tier(path, pct, true, 0) != (pct < 6 ? 2 : -1) ||
          proc::pressure_tier(path, pct, false, 0) != (pct < 6 ? 2 : -1)) {
        printf("pressure tier: %s at %d FAILED\n", path, pct);
        ++failures;
      }
    }
  }
  if (proc::pressure_tier("/Applications/Foo.app/Foo", 19, true, 0) != 0 ||
      proc::pressure_tier("/Applications/Foo.app/Foo", 5, true, 100) != -1 ||
      proc::pressure_tier("/Applications/Foo.app/Foo", 11, true, 50) != 2 ||
      proc::pressure_tier("/Applications/Foo.app/Widget.appex/Widget", 11, false, 0) != 1 ||
      proc::pressure_tier("/usr/libexec/hidd", 5, true, 0) != -1 ||
      proc::pressure_tier("/usr/libexec/example", 5, false, 0) != 3) {
    printf("pressure ordering FAILED\n");
    ++failures;
  }

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
