// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of memobj remote mappings (kernel/memobj.cpp):
//  1. Partial deallocation (prefix, suffix, interior hole, and table-full fallback) of a
//     pending remote mapping preserves surviving pages and their backing offsets.
//  2. Concurrent first access after a peer thread finishes realization and frees the pending
//     slot retries once cleanly, while genuine protection faults still return false.
//  3. Unmapping a realized mapping invalidates completed-retry state immediately.
//   scripts/test-host.sh
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../../kernel/ipc.h"
#include "../../kernel/isa_compat.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;

// The test below only invokes zero on mapped, writable memory.
extern "C" int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t value) {
  return __atomic_compare_exchange_n(addr, expected, value, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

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

namespace isa_compat {  // (memobj tells it what happens to the images' memory)
static std::atomic<uint64_t> forgotten{0};
void forget(uint64_t addr, uint64_t) { forgotten.store(addr, std::memory_order_relaxed); }
void forget_all() {}
void reset_after_fork() {}
}  // namespace isa_compat
namespace path {
static char g_shm_dir[256];
const char* shm_dir() { return g_shm_dir; }
}  // namespace path

namespace proc {
int host_pids(int32_t* out, int cap) {
  if (cap <= 0) return 0;
  out[0] = static_cast<int32_t>(getpid());
  return 1;
}
}  // namespace proc

namespace ipc {
static std::atomic<int> g_self_task{1};
static uint64_t g_port_entry[1024];
static std::atomic<uint32_t> g_next_port{1};

int current_task() { return g_self_task.load(std::memory_order_relaxed); }
int32_t pid_of_task(int task) { return task > 0 ? static_cast<int32_t>(getpid()) : -1; }

uint32_t kobject_port(mig::Kobj kind, uint64_t data) {
  (void)kind;
  uint32_t p = g_next_port.fetch_add(1, std::memory_order_relaxed);
  if (p < 1024) g_port_entry[p] = data;
  return p;
}

mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  if (name == 0 || name >= 1024 || g_port_entry[name] == 0) return mig::Kobj::kNone;
  if (data) *data = g_port_entry[name];
  return mig::Kobj::kMemEntry;
}

int port_deallocate(uint32_t name) {
  if (name > 0 && name < 1024 && g_port_entry[name]) {
    uint64_t idx = g_port_entry[name];
    g_port_entry[name] = 0;
    memobj::port_gone(idx);
  }
  return 0;
}
}  // namespace ipc

namespace vm {
bool is_free(uint64_t, uint64_t) { return true; }
bool make_shareable(uint64_t, uint64_t, int) { return false; }
int map_anon(uint64_t* addr, uint64_t len, uint64_t, uint32_t flags, int prot) {
  if (!addr || !*addr || (flags & 1)) return 3;
  void* r = mmap(reinterpret_cast<void*>(*addr), round_up(len), prot,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  return r == MAP_FAILED ? 3 : 0;
}
void mark(uint64_t, uint64_t, bool) {}
void note_ro_cache_write(uint64_t, uint64_t) {}
void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  memobj::on_unmap(addr, len);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
bool share_at(uint64_t, uint64_t, uint64_t) { return false; }
bool write_held(uint64_t) { return false; }
}  // namespace vm

}  // namespace idroid

using namespace idroid;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* msg) {
  if (ok) {
    ++g_pass;
    printf("ok %s\n", msg);
  } else {
    ++g_fail;
    fprintf(stderr, "FAIL %s\n", msg);
  }
}

static uint32_t make_4page_entry(uint8_t base_tag, uint64_t* entry_id_out) {
  const uint64_t len = 4 * vm::kPage;
  void* src = mmap(reinterpret_cast<void*>(0x400000000ull), len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (src == MAP_FAILED) fatal("mmap src failed");
  uint8_t* p = static_cast<uint8_t*>(src);
  for (int pg = 0; pg < 4; ++pg) {
    uint8_t tag = static_cast<uint8_t>(base_tag + pg);
    memset(p + pg * vm::kPage, tag, vm::kPage);
  }
  uint64_t sz = len;
  uint32_t port = 0;
  int kr = memobj::make_entry(&sz, reinterpret_cast<uint64_t>(src),
                              PROT_READ | PROT_WRITE | 0x200000u /*VM_COPY*/, 0, &port);
  vm::release(reinterpret_cast<uint64_t>(src), len);
  if (kr != 0) fatal("make_entry failed: %d", kr);
  uint64_t eid = 0;
  if (ipc::kobject_of(port, &eid) != mig::Kobj::kMemEntry) fatal("bad entry port");
  *entry_id_out = eid;
  return port;
}

static uint64_t map_remote_4page(int task, uint64_t eid, int prot) {
  uint64_t addr = 0;
  int kr = memobj::map_entry_remote(task, eid, &addr, 4 * vm::kPage, 0, 0, 0, true, prot);
  if (kr != 0) fatal("map_entry_remote failed: %d", kr);
  return addr;
}

static void unmap_backing(uint64_t addr, uint64_t len) {
  vm::release(addr, len);
}

static thread_local sigjmp_buf g_jmp;
static thread_local volatile sig_atomic_t g_jmp_armed = 0;
static std::atomic<int> g_cow_write_faults{0};

static void segv_handler(int sig, siginfo_t* si, void* ctx) {
  uint64_t fault = reinterpret_cast<uint64_t>(si->si_addr);
  if (memobj::on_remote_fault(fault)) return;
  uint64_t pc = static_cast<ucontext_t*>(ctx)->uc_mcontext.pc;
  if (memobj::handle_write_fault(sig, si->si_code, pc, fault)) {
    g_cow_write_faults.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (g_jmp_armed) {
    g_jmp_armed = 0;
    siglongjmp(g_jmp, 1);
  }
  _exit(99);
}

struct CowPeerArgs {
  std::atomic<bool>* ready;
  std::atomic<bool>* stop;
};

static void* cow_peer_thread(void* arg) {
  auto* a = static_cast<CowPeerArgs*>(arg);
  a->ready->store(true, std::memory_order_release);
  while (!a->stop->load(std::memory_order_acquire)) usleep(1000);
  return nullptr;
}

struct PeerRetryArgs {
  uint64_t addr;
  bool first_retry;
  bool second_retry;
};

static void* peer_retry_thread(void* arg) {
  auto* a = static_cast<PeerRetryArgs*>(arg);
  a->first_retry = memobj::on_remote_fault(a->addr);
  a->second_retry = memobj::on_remote_fault(a->addr);
  return nullptr;
}

struct RaceArgs {
  uint64_t addr;
  uint8_t expect;
  std::atomic<int>* ready;
  std::atomic<bool>* go;
  bool ok;
};

static void* race_reader_thread(void* arg) {
  auto* a = static_cast<RaceArgs*>(arg);
  a->ready->fetch_add(1, std::memory_order_release);
  while (!a->go->load(std::memory_order_acquire)) {}
  uint8_t v = *reinterpret_cast<const volatile uint8_t*>(a->addr);
  a->ok = (v == a->expect);
  return nullptr;
}

static void cleanup_dir(const char* dir) {
  DIR* d = opendir(dir);
  if (!d) fatal("opendir %s failed", dir);
  struct dirent* de;
  while ((de = readdir(d)) != nullptr) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    char p[512];
    snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
    unlink(p);
  }
  closedir(d);
  if (rmdir(dir) != 0) fatal("rmdir %s failed", dir);
}

int main() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[sizeof path::g_shm_dir - sizeof "/shm"];
  snprintf(root, sizeof root, "%s/memobjtest.XXXXXX", base);
  if (!mkdtemp(root)) fatal("mkdtemp failed");
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/shm", root);

  // Reserve a portion of the remote VA window as PROT_NONE so MAP_FIXED is safe on any host.
  void* res = mmap(reinterpret_cast<void*>(0x410000000ull), 64ull << 20, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  if (res == MAP_FAILED) fatal("reserve remote window failed");

  shm::init();
  memobj::init();

  // The backing directory may be absent at first use or disappear between allocations.
  for (int i = 0; i < 2; ++i) {
    uint64_t len = vm::kPage;
    uint32_t port = 0;
    check(memobj::make_entry(&len, 0, 0x020000 /*NAMED_CREATE*/, 0, &port) == 0 && port,
          i ? "recreate removed backing directory" : "create missing backing directory");
    ipc::port_deallocate(port);
    if (!i) cleanup_dir(path::g_shm_dir);
  }

  const uint64_t page = 0x410000000ull;
  memobj::on_protect(page, vm::kPage, PROT_READ | PROT_EXEC);
  check(!isa_compat::forgotten.load(), "RX keeps instruction tracking");
  memobj::on_protect(page, vm::kPage, PROT_READ | PROT_WRITE | PROT_EXEC);
  check(isa_compat::forgotten.load() == page, "writable code drops instruction tracking without CoW");

  struct sigaction sa {};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);

  // MADV_ZERO should release resident shared anonymous memory. Query
  // residency before reading it back, since a read can populate it again.
  {
    constexpr size_t n = 4 * vm::kPage;
    auto* bytes = static_cast<unsigned char*>(mmap(nullptr, n, PROT_READ | PROT_WRITE,
                                                  MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    if (bytes == MAP_FAILED) fatal("shared zero mapping");
    memset(bytes, 0xab, n);
    check(memobj::zero(reinterpret_cast<uint64_t>(bytes + vm::kPage), 2 * vm::kPage) == 0,
          "zero a shared range");
    unsigned char resident[n / 4096]{};
    check(mincore(bytes, n, resident) == 0 && !(resident[vm::kPage / sysconf(_SC_PAGESIZE)] & 1),
          "shared zero releases backing");
    check(bytes[vm::kPage - 1] == 0xab && !bytes[vm::kPage] && !bytes[3 * vm::kPage - 1] &&
          bytes[3 * vm::kPage] == 0xab, "shared zero preserves both edges");
    munmap(bytes, n);
  }

  // 0. What mach_vm_region answers of memory ikernel made for a message, as it is shared in part,
  // copied on write, protected and unmapped: the host's map at each step, met once.
  {
    const uint64_t at = 0x400000000ull, len = 4 * vm::kPage;
    void* m = mmap(reinterpret_cast<void*>(at), 2 * len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (m == MAP_FAILED) fatal("mmap noted memory failed");
    // The regions met from `at` on: each begins at or after the end of the one before.
    const auto regions = [&](std::initializer_list<memobj::Region> want) {
      uint64_t next = at;
      for (const memobj::Region& w : want) {
        memobj::Region r{};
        if (!memobj::region(next, &r) || r.lo != w.lo || r.hi != w.hi || r.prot != w.prot || r.shared != w.shared) {
          printf("at %#llx: %#llx-%#llx prot %d shared %d\n", (unsigned long long)next, (unsigned long long)r.lo,
                 (unsigned long long)r.hi, r.prot, r.shared);
          return false;
        }
        next = r.hi;
      }
      return true;
    };
    const uint64_t page = vm::kPage;
    constexpr int kRw = PROT_READ | PROT_WRITE;
    memobj::note_region(at, len);
    check(regions({{at, at + len, 0, kRw, false}, {at + len, at + 2 * len, 0, kRw, false}}),
          "a noted block, then the rest of the host's mapping");
    memobj::on_protect(at, 2 * len, PROT_READ);  // (which the host then refuses)
    check(regions({{at, at + 2 * len, 0, kRw, false}}), "a refused protection is not answered");
    memobj::note_region(at, len);
    check(mprotect(reinterpret_cast<void*>(at), page, PROT_READ) == 0, "protect the first page");
    memobj::on_protect(at, page, PROT_READ);
    check(regions({{at, at + page, 0, PROT_READ, false}, {at + page, at + 2 * len, 0, kRw, false}}),
          "protected in part: the host's map answers");
    mprotect(reinterpret_cast<void*>(at), page, kRw);
    memobj::note_region(at, len);
    uint64_t size = page;
    uint32_t port = 0;
    check(memobj::make_entry(&size, at + page, kRw | 0x400000u /*VM_SHARE*/, 0, &port) == 0, "share its second page");
    check(regions({{at, at + page, 0, kRw, false},
                   {at + page, at + 2 * page, 0, kRw, true},
                   {at + 2 * page, at + 2 * len, 0, kRw, false}}),
          "shared in part: three regions, the middle one shared");
    ipc::port_deallocate(port);
    vm::release(at, 2 * len);
    memobj::Region r{};
    check(!memobj::region(at, &r) || r.lo >= at + 2 * len, "nothing is there once it is unmapped");
  }

  // 1. Prefix partial deallocation: unmap page 0 of [0..4), keep pages [1..4).
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x10, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    unmap_backing(va, vm::kPage);
    check(!memobj::on_remote_fault(va), "prefix unmap: page 0 is unmapped");
    check(memobj::on_remote_fault(va + vm::kPage), "prefix unmap: page 1 faults in");
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[vm::kPage] == 0x11 && p[2 * vm::kPage] == 0x12 && p[3 * vm::kPage] == 0x13,
          "prefix unmap: surviving pages preserve exact backing offsets");
    unmap_backing(va + vm::kPage, 3 * vm::kPage);
    ipc::port_deallocate(port);
  }

  // 2. Suffix partial deallocation: unmap page 3 of [0..4), keep pages [0..3).
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x20, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    unmap_backing(va + 3 * vm::kPage, vm::kPage);
    check(!memobj::on_remote_fault(va + 3 * vm::kPage), "suffix unmap: page 3 is unmapped");
    check(memobj::on_remote_fault(va), "suffix unmap: page 0 faults in");
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[0] == 0x20 && p[vm::kPage] == 0x21 && p[2 * vm::kPage] == 0x22,
          "suffix unmap: surviving pages preserve exact backing offsets");
    unmap_backing(va, 3 * vm::kPage);
    ipc::port_deallocate(port);
  }

  // 3. Interior hole deallocation: unmap page 1 of [0..4), split into [0..1) and [2..4).
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x30, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    unmap_backing(va + vm::kPage, vm::kPage);
    check(!memobj::on_remote_fault(va + vm::kPage), "hole unmap: hole page 1 is unmapped");
    check(memobj::on_remote_fault(va), "hole unmap: left page 0 faults in");
    check(memobj::on_remote_fault(va + 2 * vm::kPage), "hole unmap: right pages 2..3 fault in");
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[0] == 0x30 && p[2 * vm::kPage] == 0x32 && p[3 * vm::kPage] == 0x33,
          "hole unmap: both split halves preserve exact backing offsets");
    unmap_backing(va, vm::kPage);
    unmap_backing(va + 2 * vm::kPage, 2 * vm::kPage);
    ipc::port_deallocate(port);
  }

  // 4. Interior hole when all 512 pending slots are full: realizes mapping before unmap.
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x40, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    int filled = 0;
    for (;;) {
      uint64_t dummy_va = 0;
      int kr = memobj::map_entry_remote(2, eid, &dummy_va, vm::kPage, 0, 0, 0, true, PROT_READ);
      if (kr != 0) break;
      ++filled;
    }
    check(filled == 511, "table-full setup fills remaining 511 pending slots");
    unmap_backing(va + vm::kPage, vm::kPage);
    const auto* p = reinterpret_cast<const uint8_t*>(va);
    check(p[0] == 0x40 && p[2 * vm::kPage] == 0x42 && p[3 * vm::kPage] == 0x43,
          "table-full hole fallback: surviving halves mapped at exact offsets");
    check(!memobj::on_remote_fault(va + vm::kPage),
          "table-full hole fallback: hole page 1 is unmapped and invalidated");
    unmap_backing(va, vm::kPage);
    unmap_backing(va + 2 * vm::kPage, 2 * vm::kPage);
    memobj::task_gone(2);
    ipc::port_deallocate(port);
  }

  // 5. Completed-mapping single retry for late peer fault, followed by genuine fault rejection.
  {
    uint64_t eid = 0;
    uint32_t port = make_4page_entry(0x50, &eid);
    uint64_t va = map_remote_4page(1, eid, PROT_READ);
    check(memobj::on_remote_fault(va), "first thread realizes PROT_READ mapping");
    PeerRetryArgs pa{va, false, true};
    pthread_t th;
    pthread_create(&th, nullptr, peer_retry_thread, &pa);
    pthread_join(th, nullptr);
    check(pa.first_retry, "late peer thread gets single retry after slot cleared");
    check(!pa.second_retry, "second fault on same page+generation rejected (genuine fault)");

    // Real SIGSEGV write to PROT_READ realized mapping must deliver a fault (not loop).
    g_jmp_armed = 1;
    bool caught_prot_fault = false;
    if (sigsetjmp(g_jmp, 1) == 0) {
      *reinterpret_cast<volatile uint8_t*>(va) = 0xFF;
    } else {
      caught_prot_fault = true;
    }
    g_jmp_armed = 0;
    check(caught_prot_fault, "write to PROT_READ realized remote mapping delivers SIGSEGV");

    // 6. After unmap, a fresh thread gets no retry on the unmapped address.
    unmap_backing(va, 4 * vm::kPage);
    PeerRetryArgs pa2{va, true, true};
    pthread_create(&th, nullptr, peer_retry_thread, &pa2);
    pthread_join(th, nullptr);
    check(!pa2.first_retry, "unmap invalidates completed-retry state");
    ipc::port_deallocate(port);
  }

  // 7. Real multi-threaded SIGSEGV first-access race across 32 iterations.
  {
    bool all_ok = true;
    for (int iter = 0; iter < 32; ++iter) {
      uint64_t eid = 0;
      uint8_t tag = static_cast<uint8_t>(0x60 + (iter & 0x3f));
      uint32_t port = make_4page_entry(tag, &eid);
      uint64_t va = map_remote_4page(1, eid, PROT_READ);
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      RaceArgs a1{va, tag, &ready, &go, false};
      RaceArgs a2{va + 2 * vm::kPage, static_cast<uint8_t>(tag + 2), &ready, &go, false};
      pthread_t t1, t2;
      pthread_create(&t1, nullptr, race_reader_thread, &a1);
      pthread_create(&t2, nullptr, race_reader_thread, &a2);
      while (ready.load(std::memory_order_acquire) < 2) {}
      go.store(true, std::memory_order_release);
      pthread_join(t1, nullptr);
      pthread_join(t2, nullptr);
      if (!a1.ok || !a2.ok) all_ok = false;
      unmap_backing(va, 4 * vm::kPage);
      ipc::port_deallocate(port);
    }
    check(all_ok, "32x concurrent two-thread SIGSEGV first-access race succeeded");
  }

  // 8. Concurrent first accesses to distinct remote mappings (4 threads x 32 iterations):
  //    unrelated busy slots earlier in the table must not block or abort a later matching slot.
  {
    bool all_ok = true;
    for (int iter = 0; iter < 32; ++iter) {
      constexpr int kN = 4;
      uint32_t ports[kN];
      uint64_t vas[kN];
      uint8_t tags[kN];
      for (int k = 0; k < kN; ++k) {
        uint64_t eid = 0;
        tags[k] = static_cast<uint8_t>(0x80 + ((iter * kN + k) & 0x7f));
        ports[k] = make_4page_entry(tags[k], &eid);
        vas[k] = map_remote_4page(1, eid, PROT_READ);
      }
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      RaceArgs args[kN];
      pthread_t ths[kN];
      for (int k = 0; k < kN; ++k) {
        args[k] = {vas[k] + static_cast<uint64_t>(k) * vm::kPage,
                   static_cast<uint8_t>(tags[k] + k), &ready, &go, false};
        pthread_create(&ths[k], nullptr, race_reader_thread, &args[k]);
      }
      while (ready.load(std::memory_order_acquire) < kN) {}
      go.store(true, std::memory_order_release);
      for (int k = 0; k < kN; ++k) {
        pthread_join(ths[k], nullptr);
        if (!args[k].ok) all_ok = false;
        unmap_backing(vas[k], 4 * vm::kPage);
        ipc::port_deallocate(ports[k]);
      }
    }
    check(all_ok, "32x concurrent 4-thread SIGSEGV first access on distinct remote mappings");
  }

  // 9. CoW snapshot write-fault eligibility and multi-threaded SIGSEGV recovery (exercises
  //    Linux 4.19 CONFIG_SPECULATIVE_PAGE_FAULT, which reports multi-threaded write-protection
  //    SIGSEGV with si_code == SEGV_MAPERR).
  {
    const uint64_t cow_len = 8 * vm::kPage;  // 128 KiB >= kCowMinSize
    const uint64_t src_va = 0x400000000ull;
    const uint64_t dst_va = 0x400100000ull;
    const uint64_t unmapped_va = 0x400200000ull;
    void* src = mmap(reinterpret_cast<void*>(src_va), cow_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    void* dst = mmap(reinterpret_cast<void*>(dst_va), cow_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (src == MAP_FAILED || dst == MAP_FAILED) fatal("mmap cow test failed");
    if (mmap(reinterpret_cast<void*>(unmapped_va), vm::kPage, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
      fatal("mmap unmapped probe failed");
    memset(src, 0x5A, cow_len);
    memset(dst, 0x11, cow_len);

    // 9a. Exercise production handle_write_fault() explicitly for both SEGV_MAPERR and
    //     SEGV_ACCERR, plus non-data / unmapped rejections.
    check(memobj::vm_copy(src_va, cow_len, dst_va) == 0, "CoW vm_copy eligibility setup");
    check(!memobj::handle_write_fault(SIGSEGV, SI_USER, 0x100000000ull, dst_va + 12),
          "handle_write_fault rejects user-sent SIGSEGV");
    check(!memobj::handle_write_fault(SIGSEGV, SEGV_MAPERR, dst_va + 12, dst_va + 12),
          "handle_write_fault rejects instruction-fetch fault (pc == addr)");
    check(!memobj::handle_write_fault(SIGBUS, SEGV_ACCERR, 0x100000000ull, dst_va + 12),
          "handle_write_fault rejects non-SIGSEGV");
    check(memobj::handle_write_fault(SIGSEGV, SEGV_MAPERR, 0x100000000ull, dst_va + 12),
          "handle_write_fault accepts SEGV_MAPERR on tracked CoW dst");
    check(memobj::handle_write_fault(SIGSEGV, SEGV_ACCERR, 0x100000000ull, src_va + 12),
          "handle_write_fault accepts SEGV_ACCERR on tracked CoW src");
    check(!memobj::handle_write_fault(SIGSEGV, SEGV_MAPERR, 0x100000000ull, unmapped_va),
          "handle_write_fault rejects unmapped address");

    // 9b. Real multi-threaded SIGSEGV write fault through shared handle_write_fault().
    memset(src, 0x5A, cow_len);
    memset(dst, 0x11, cow_len);
    std::atomic<bool> peer_ready{false};
    std::atomic<bool> stop_peer{false};
    CowPeerArgs peer_args{&peer_ready, &stop_peer};
    pthread_t peer;
    if (pthread_create(&peer, nullptr, cow_peer_thread, &peer_args) != 0)
      fatal("cannot start CoW peer");
    while (!peer_ready.load(std::memory_order_acquire)) usleep(100);

    int kr = memobj::vm_copy(src_va, cow_len, dst_va);
    check(kr == 0, "multi-threaded CoW vm_copy succeeded");
    g_cow_write_faults.store(0, std::memory_order_relaxed);
    volatile uint8_t* dp = reinterpret_cast<volatile uint8_t*>(dst_va);
    const volatile uint8_t* sp = reinterpret_cast<const volatile uint8_t*>(src_va);
    uint8_t before = dp[16];
    dp[12] = 0xA5;  // triggers write fault on write-protected CoW mapping while peer thread is live
    check(g_cow_write_faults.load(std::memory_order_relaxed) == 1,
          "multi-threaded CoW dst write actually entered handle_write_fault");
    check(before == 0x5A && dp[12] == 0xA5 && sp[12] == 0x5A,
          "multi-threaded CoW write fault unprotects dst and preserves src");

    // Genuine unmapped (PROT_NONE) write while peer thread is live must still deliver SIGSEGV.
    g_jmp_armed = 1;
    bool caught_unmapped = false;
    if (sigsetjmp(g_jmp, 1) == 0) {
      *reinterpret_cast<volatile uint8_t*>(unmapped_va) = 0x42;
    } else {
      caught_unmapped = true;
    }
    g_jmp_armed = 0;
    check(caught_unmapped && g_cow_write_faults.load(std::memory_order_relaxed) == 1,
          "multi-threaded write to unmapped page still delivers SIGSEGV");

    stop_peer.store(true, std::memory_order_release);
    pthread_join(peer, nullptr);
    vm::release(src_va, cow_len);
    vm::release(dst_va, cow_len);
    vm::release(unmapped_va, vm::kPage);
  }

  // 10. Sub-range shared memory entries (CoreAudio ring-buffer pattern): making a shared
  //     entry from an interior slice of an already-shared mapping must return a view into the
  //     same backing file at the slice's offset without overwriting/severing the original
  //     mapping; parent-based sub-range entries and remote mappings must honor the base offset.
  {
    const uint64_t full_len = 4 * vm::kPage;
    const uint64_t src_va = 0x400300000ull;
    const uint64_t peer_va = 0x400340000ull;
    const uint64_t ring1_va = 0x400380000ull;
    const uint64_t ring2_va = 0x400390000ull;
    const uint64_t child_va = 0x4003a0000ull;

    void* src = mmap(reinterpret_cast<void*>(src_va), full_len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (src == MAP_FAILED) fatal("mmap sub-range test failed");
    memset(src, 0x11, full_len);

    uint64_t sz = full_len;
    uint32_t full_port = 0;
    check(memobj::make_entry(&sz, src_va, PROT_READ | PROT_WRITE, 0, &full_port) == 0 && full_port != 0,
          "sub-range: make full shared entry");

    uint64_t full_eid = 0;
    ipc::kobject_of(full_port, &full_eid);
    uint64_t mapped_peer = peer_va;
    check(memobj::map_entry(full_eid, &mapped_peer, full_len, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: map full entry in peer");

    // Extract interior page [src_va + 2*kPage, src_va + 3*kPage) as a shared entry.
    uint64_t sub_sz = vm::kPage;
    uint32_t sub_port = 0;
    check(memobj::make_entry(&sub_sz, src_va + 2 * vm::kPage, PROT_READ | PROT_WRITE, 0, &sub_port) == 0 &&
              sub_port != 0,
          "sub-range: make interior shared view");

    uint64_t sub_eid = 0;
    ipc::kobject_of(sub_port, &sub_eid);
    uint64_t r1 = ring1_va, r2 = ring2_va;
    check(memobj::map_entry(sub_eid, &r1, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0 &&
              memobj::map_entry(sub_eid, &r2, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: double-map interior view");

    auto* p_src = reinterpret_cast<volatile uint8_t*>(src_va + 2 * vm::kPage);
    auto* p_peer = reinterpret_cast<volatile uint8_t*>(peer_va + 2 * vm::kPage);
    auto* p_r1 = reinterpret_cast<volatile uint8_t*>(ring1_va);
    auto* p_r2 = reinterpret_cast<volatile uint8_t*>(ring2_va);

    p_peer[64] = 0xCA;
    check(p_src[64] == 0xCA && p_r1[64] == 0xCA && p_r2[64] == 0xCA,
          "sub-range: peer write visible in original mapping and both ring views");

    p_r2[128] = 0x55;
    check(p_peer[128] == 0x55 && p_src[128] == 0x55 && p_r1[128] == 0x55,
          "sub-range: ring view write visible in peer and original mapping");

    // Parent-based sub-range entry at non-zero offset (page 3).
    uint64_t child_sz = vm::kPage;
    uint32_t child_port = 0;
    check(memobj::make_entry(&child_sz, 3 * vm::kPage, PROT_READ | PROT_WRITE, full_port, &child_port) == 0 &&
              child_port != 0,
          "sub-range: make parent-based child entry with offset");
    uint64_t child_eid = 0;
    ipc::kobject_of(child_port, &child_eid);
    uint64_t cva = child_va;
    check(memobj::map_entry(child_eid, &cva, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: map parent-based child entry");
    auto* p_child = reinterpret_cast<volatile uint8_t*>(child_va);
    auto* p_peer3 = reinterpret_cast<volatile uint8_t*>(peer_va + 3 * vm::kPage);
    p_child[32] = 0x7E;
    check(p_peer3[32] == 0x7E, "sub-range: parent-based child view shares page 3 with parent");

    // Remote map of sub-range view must resolve backing + base offset.
    uint64_t rem_va = 0;
    check(memobj::map_entry_remote(1, sub_eid, &rem_va, vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) == 0,
          "sub-range: remote map interior view");
    auto* p_rem = reinterpret_cast<volatile uint8_t*>(rem_va);
    check(p_rem[64] == 0xCA && p_rem[128] == 0x55, "sub-range: remote map reads live shared bytes at offset");
    p_rem[192] = 0x9B;
    check(p_peer[192] == 0x9B, "sub-range: remote map write visible in peer");

    // Bounds enforcement on sub-range views: oversized mappings, out-of-range offsets,
    // overflow offsets, and oversized child views must be rejected so neighboring pages
    // (such as page 3 beyond the 1-page view at page 2) cannot be mapped or modified.
    const uint64_t oob_va = 0x4003b0000ull;
    uint64_t bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, 2 * vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject oversized local map past view end");
    bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, vm::kPage, 0, 0, vm::kPage, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject local map at offset >= view size");
    bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, 0, 0, 0, vm::kPage, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject size=0 local map at offset >= view size");
    bad_va = oob_va;
    check(memobj::map_entry(sub_eid, &bad_va, vm::kPage, 0, 0, UINT64_MAX - vm::kPage + 1, false,
                            PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject local map with overflowing offset");
    uint64_t bad_rem = 0;
    check(memobj::map_entry_remote(1, sub_eid, &bad_rem, 2 * vm::kPage, 0, 0, 0, false, PROT_READ | PROT_WRITE) != 0,
          "sub-range: reject oversized remote map past view end");
    check(memobj::map_entry_remote(1, sub_eid, &bad_rem, vm::kPage, 0, 0, vm::kPage, false, PROT_READ | PROT_WRITE) !=
              0,
          "sub-range: reject remote map at offset >= view size");
    uint64_t bad_child_sz = 2 * vm::kPage;
    uint32_t bad_child_port = 0;
    check(memobj::make_entry(&bad_child_sz, 0, PROT_READ | PROT_WRITE, sub_port, &bad_child_port) != 0 &&
              bad_child_port == 0,
          "sub-range: reject child view larger than parent view");
    bad_child_sz = vm::kPage;
    check(memobj::make_entry(&bad_child_sz, vm::kPage, PROT_READ | PROT_WRITE, sub_port, &bad_child_port) != 0 &&
              bad_child_port == 0,
          "sub-range: reject child view at offset >= parent view size");
    bad_child_sz = vm::kPage;
    check(memobj::make_entry(&bad_child_sz, UINT64_MAX - vm::kPage + 1, PROT_READ | PROT_WRITE, sub_port,
                             &bad_child_port) != 0 &&
              bad_child_port == 0,
          "sub-range: reject child view with overflowing offset");
    check(p_peer3[32] == 0x7E, "sub-range: neighboring page 3 unchanged after rejected view ops");

    unmap_backing(rem_va, vm::kPage);
    vm::release(child_va, vm::kPage);
    vm::release(ring2_va, vm::kPage);
    vm::release(ring1_va, vm::kPage);
    vm::release(peer_va, full_len);
    vm::release(src_va, full_len);
    ipc::port_deallocate(child_port);
    ipc::port_deallocate(sub_port);
    ipc::port_deallocate(full_port);
  }

  cleanup_dir(path::g_shm_dir);
  if (rmdir(root) != 0) fatal("rmdir %s failed", root);
  printf("memobjtest: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
