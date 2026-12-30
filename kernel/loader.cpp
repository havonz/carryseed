// SPDX-License-Identifier: GPL-3.0-or-later

#include "loader.h"
#include "identity.h"
#include "isa_compat.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <alloca.h>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "commpage.h"
#include "darwin.h"
#include "gpu.h"
#include "log.h"
#include "macho.h"
#include "path.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"

namespace idroid::loader {

SharedCache g_cache;
uint32_t g_platform = 2;  // PLATFORM_IOS by default; updated from LC_BUILD_VERSION

namespace {

struct CacheMapping { uint64_t addr, size, file_off; uint32_t max_prot, init_prot; };

// Pre-parsed shared cache layout captured during the first full map_shared_cache() and
// inherited across fork(). Read-only/RX subcache segments + the read-only dynamic region
// stay mapped across exec_image(); only the writable segments (3 .dylddata files on iOS
// 27) are remapped fresh per process.
constexpr int kMaxWrFiles = 64;
constexpr int kMaxWrMaps = 256;
constexpr int kMaxRoRanges = 256;

struct WrMap {
  uint64_t addr, size, file_off;
  uint32_t init_prot;
  int file_idx;
};

constexpr char kArm64e[] = "dyld_shared_cache_arm64e";
constexpr char kArm64eX1[] = "dyld_shared_cache_arm64e_x1";
const char* g_cache_name = kArm64e;
char g_cache_dir[256];

// The cache's main file as the guest names it: in g_cache_dir, wherever that is.
const char* cache_guest_path() {
  static char p[320];
  snprintf(p, sizeof p, "%s/%s", g_cache_dir, g_cache_name);
  return p;
}
char g_wr_files[kMaxWrFiles][path::kMax];
int g_nwr_files = 0;
WrMap g_wr_maps[kMaxWrMaps];
int g_nwr_maps = 0;
vm::Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
bool g_cache_ready = false;
bool g_cache_overflow = false;

template <typename T>
T rd(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }

bool is_subcache(const char* name) {
  if (g_cache_name == kArm64eX1 && !strcmp(name, "dyld_shared_cache_arm64e_x1.idroid-islands")) return true;
  size_t n = strlen(g_cache_name);
  if (strncmp(name, g_cache_name, n) != 0 || name[n] != '.') return false;
  const char* suffix = name + n + 1;
  size_t digits = strspn(suffix, "0123456789");
  if (!digits) return false;
  suffix += digits;
  if (!*suffix) return true;
  if (strncmp(suffix, ".dyld", 5) != 0) return false;
  suffix += 5;
  return *suffix && !suffix[strspn(suffix, "abcdefghijklmnopqrstuvwxyz")];
}

int to_host_prot(uint32_t p) {
  int r = 0;
  if (p & 1) r |= PROT_READ;
  if (p & 2) r |= PROT_WRITE;
  if (p & 4) r |= PROT_EXEC;
  return r;
}

struct CacheTLS {
  std::vector<vm::Range> executable;
  std::vector<uint64_t> deferred;
};

void map_cache_file(const char* host_path, bool first, CacheTLS& tls) {
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) fatal("open %s: %s", host_path, strerror(errno));
  uint8_t hdr[0x200];
  if (pread(fd, hdr, sizeof hdr, 0) != sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0) {
    close(fd);
    return;
  }
  // fwprep writes TSDR only for caches whose executable mappings leave
  // no nearby space for some TLS reads. Never persist the runtime traps.
  const char* leaf = strrchr(host_path, '/') + 1;
  const bool helper = !first && !strcmp(leaf + strlen(g_cache_name), ".999.dyldtls");
  if (helper && !memcmp(hdr + 0x1e0, "TSDR", 4)) {
    const uint32_t count = rd<uint32_t>(hdr + 0x1e4);
    const uint64_t offset = rd<uint64_t>(hdr + 0x1e8);
    const uint64_t bytes = uint64_t(count) * sizeof(uint64_t);
    struct stat st;
    if (rd<uint32_t>(hdr + 0x1fc) != 3 || memcmp(hdr + 0x58, g_cache.uuid, 16) ||
        !count || count > (1u << 20) ||
        offset < vm::kPage || offset % vm::kPage || fstat(fd, &st) ||
        offset > uint64_t(st.st_size) || uint64_t(st.st_size) - offset != bytes)
      fatal("invalid TLS table in %s", leaf);
    tls.deferred.resize(count);
    if (pread(fd, tls.deferred.data(), bytes, offset) != static_cast<ssize_t>(bytes))
      fatal("short TLS table in %s", leaf);
  }
  int wr_file_idx = -1;
  uint32_t moff = rd<uint32_t>(hdr + 0x10), mcount = rd<uint32_t>(hdr + 0x14);
  for (uint32_t i = 0; i < mcount; ++i) {
    uint8_t m[32];
    if (pread(fd, m, sizeof m, moff + i * 32) != sizeof m) fatal("short read %s", host_path);
    CacheMapping cm{rd<uint64_t>(m), rd<uint64_t>(m + 8), rd<uint64_t>(m + 16),
                    rd<uint32_t>(m + 24), rd<uint32_t>(m + 28)};
    if (!vm::range_in_guest(cm.addr, cm.size)) fatal("cache mapping %#llx outside the guest", (unsigned long long)cm.addr);
    // __TPRO_CONST and __DATA_CONST start read-only; dyld makes them writable with
    // mprotect when it must. TPRO hardware is not there: dyld is told so (no
    // dyld_hw_tpro in apple[]).
    void* r = mmap(reinterpret_cast<void*>(cm.addr), cm.size, to_host_prot(cm.init_prot),
                   MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(cm.file_off));
    if (r == MAP_FAILED) fatal("map %s @%#llx: %s", host_path, (unsigned long long)cm.addr, strerror(errno));
    vm::mark(cm.addr, cm.size, true);
    if (!helper && (cm.init_prot & 5) == 5 && !(cm.max_prot & 2))
      tls.executable.push_back({cm.addr, cm.addr + cm.size});
    if (first && (!g_cache.base || cm.addr < g_cache.base)) g_cache.base = cm.addr;
    if ((cm.addr & (vm::kPage - 1)) || (cm.size & (vm::kPage - 1))) {
      g_cache_overflow = true;
    } else if ((cm.max_prot & 2) || (cm.init_prot & 2)) {
      if (wr_file_idx < 0) {
        if (g_nwr_files < kMaxWrFiles) {
          wr_file_idx = g_nwr_files++;
          snprintf(g_wr_files[wr_file_idx], sizeof g_wr_files[0], "%s", host_path);
        } else {
          g_cache_overflow = true;
        }
      }
      if (wr_file_idx >= 0 && g_nwr_maps < kMaxWrMaps) {
        g_wr_maps[g_nwr_maps++] = {cm.addr, cm.size, cm.file_off, cm.init_prot, wr_file_idx};
      } else {
        g_cache_overflow = true;
      }
    } else {
      if (g_nro_ranges < kMaxRoRanges) {
        g_ro_ranges[g_nro_ranges++] = {cm.addr, cm.addr + vm::round_up(cm.size)};
      } else {
        g_cache_overflow = true;
      }
    }
    ILOG(kLoad, "cache %s: %#llx+%#llx prot %u", strrchr(host_path, '/') + 1,
         (unsigned long long)cm.addr, (unsigned long long)cm.size, cm.init_prot);
  }
  if (first) {
    memcpy(g_cache.uuid, hdr + 0x58, 16);
    // dyldInCacheMH / dyldInCacheEntry (dyld_cache_header offsets 0x78/0x80, dyld-1378)
    g_cache.dyld_mh = rd<uint64_t>(hdr + 0x78);
    g_cache.dyld_entry = rd<uint64_t>(hdr + 0x80);
    g_cache.size = rd<uint64_t>(hdr + 0xE8);  // sharedRegionSize
    g_cache.dynamic_offset = rd<uint64_t>(hdr + 0x1F0);
    g_cache.dynamic_size = rd<uint64_t>(hdr + 0x1F8);
    struct stat st;
    fstat(fd, &st);
    // As the guest's stat reports it: dyld compares the two.
    g_cache.dev = static_cast<uint32_t>(trap::volume_dev(host_path));
    g_cache.ino = st.st_ino;
  }
  close(fd);
}

// The cache's dynamic region: on iOS launchd's dyld builds it and the kernel copies it
// next to the cache. Layout (dyld-1378 DynamicRegion, v3): magic[16], FileIdTuple
// {fsid_t, fsobj_id_t}, u32 osCryptexPathOffset, u32 cachePathOffset, u64 pad,
// u128 systemWideFunctionVariantFlags, u128 processorFunctionVariantFlags; strings after.
void make_dynamic_region(const char* guest_dir) {
  if (!g_cache.dynamic_offset || !g_cache.dynamic_size) return;
  uint64_t addr = g_cache.base + g_cache.dynamic_offset;
  uint64_t len = vm::round_up(g_cache.dynamic_size);
  if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("dynamic region: %s", strerror(errno));
  vm::mark(addr, len, true);
  auto* p = reinterpret_cast<uint8_t*>(addr);
  // dyld-1066 and dyld-1165 expect the original 32-byte file ID record.
  const auto& id = identity::get();
  const bool v0 = identity::phone() &&
                  (!strncmp(id.os_version, "16.", 3) || !strncmp(id.os_version, "17.", 3));
  memcpy(p, v0 ? "dyld_data    v0" : "dyld_data    v3", 16);
  uint32_t fsid[2] = {static_cast<uint32_t>(g_cache.dev), 0};
  uint32_t objid[2] = {static_cast<uint32_t>(g_cache.ino), static_cast<uint32_t>(g_cache.ino >> 32)};
  memcpy(p + 16, fsid, 8);
  memcpy(p + 24, objid, 8);
  if (!v0) {
    // The OS cryptex's path is empty where the cache is on the System volume (watchOS).
    static const char kCryptex[] = "/System/Cryptexes/OS";
    bool cryptex = strncmp(guest_dir, kCryptex, sizeof kCryptex - 1) == 0;
    uint32_t cryptex_off = 80;
    memcpy(p + 32, &cryptex_off, 4);
    strcpy(reinterpret_cast<char*>(p + cryptex_off), cryptex ? kCryptex : "");
    uint32_t cache_off = 256;
    memcpy(p + 36, &cache_off, 4);
    strcpy(reinterpret_cast<char*>(p + cache_off), cache_guest_path());
  }
  mprotect(p, len, PROT_READ);
  register_file(g_cache.dev, g_cache.ino, cache_guest_path());
}

void cache_uuid_hex(char* out) {
  static const char kHex[] = "0123456789abcdef";
  for (int i = 0; i < 16; i++) {
    out[2 * i] = kHex[g_cache.uuid[i] >> 4];
    out[2 * i + 1] = kHex[g_cache.uuid[i] & 15];
  }
  out[32] = 0;
}

// Where there is a GPU, the window server composites with Metal as it does on a phone:
// the two functions of QuartzCore that fwprep turned to the CPU renderer in the cache's
// file (codePatches in tools/fwprep/cache.go) get their first instructions back, in this
// process's copy of the pages. A word that is neither the patch's nor the original's is
// another cache: left alone.
void restore_metal_compositor() {
  struct Word { uint64_t addr; uint32_t patched, original; };
  static const Word kWords[] = {
      {0x184301BB4, 0x140DBE09, 0xD503237F},  // AccelServer::renderer: b sw_renderer / pacibsp
      {0x1846BA540, 0xD2800000, 0xD503237F},  // CAMetalContextCreate: mov x0, #0 / pacibsp
      {0x1846BA544, 0xD65F03C0, 0xA9BE4FF4},  //   ret / stp x20, x19, [sp, #-0x20]!
  };
  for (const Word& w : kWords) {
    auto* p = reinterpret_cast<uint32_t*>(w.addr);
    if (!vm::range_in_guest(w.addr, 4) || (*p != w.patched && *p != w.original)) {
      logf("ikernel: the cache's QuartzCore is not the one known: the window server stays on the CPU");
      return;
    }
  }
  for (const Word& w : kWords)
    if (*reinterpret_cast<uint32_t*>(w.addr) != w.original && !vm::write_code(w.addr, &w.original, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)w.addr, strerror(errno));
}

// The same for a cache whose patches fwprep keeps a list of its own for (a watch's: the
// window server's two, and the face gallery left empty): fwprep wrote what its patches
// replaced into a file beside the cache when it prepared this firmware (restoreFile in
// tools/fwprep/cache.go: "uuid HEX", then "ADDRESS WORD" a line), and those words go back, in
// this process's copy of the pages. Nothing of the firmware is in ikernel for it. The file
// must be this cache's, by the UUID in the cache's header; a root without one (prepared
// before fwprep kept it) stays as it is, drawn on the CPU. Where the window server is kept
// from the GPU (--gpu-not backboardd: a GPU that draws for the apps alone), the words are
// those of fwprep's second file, which has all but the window server's (appsRestoreFile).
void restore_replaced_words(const char* host_dir) {
  char p[path::kMax];
  snprintf(p, sizeof p, "%s/%s", host_dir,
           gpu::kept_from("backboardd") ? "idroid-restore-apps" : "idroid-restore");
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: no %s: the window server stays on the CPU", p);
    return;
  }
  char text[4096];
  ssize_t n = read(fd, text, sizeof text - 1);
  close(fd);
  if (n <= 0) return;
  text[n] = 0;
  char uuid[40] = "uuid ";
  cache_uuid_hex(uuid + 5);
  uuid[37] = '\n';
  uuid[38] = 0;
  if (strncmp(text, uuid, 38) != 0) {
    logf("ikernel: %s is another cache's: the window server stays on the CPU", p);
    return;
  }
  struct Word { uint64_t addr; uint32_t word; };
  Word words[64];
  int count = 0;
  for (char* line = text + 38; *line && count < 64;) {
    char* end;
    uint64_t addr = strtoull(line, &end, 16);
    if (end == line || *end != ' ') break;
    char* word = end + 1;
    uint64_t w = strtoull(word, &end, 16);
    if (end == word || (*end != '\n' && *end != 0) || w > 0xFFFFFFFFull) break;
    if (!vm::range_in_guest(addr, 4) || (addr & 3)) {
      logf("ikernel: %s names %#llx, which is not the cache's code: nothing restored", p,
           (unsigned long long)addr);
      return;
    }
    words[count++] = {addr, static_cast<uint32_t>(w)};
    line = *end ? end + 1 : end;
  }
  for (int i = 0; i < count; i++)
    if (*reinterpret_cast<uint32_t*>(words[i].addr) != words[i].word &&
        !vm::write_code(words[i].addr, &words[i].word, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)words[i].addr, strerror(errno));
  logf("ikernel: %d words of the cache restored for the GPU (%s)", count, p);
}

// Every iPhone's counter runs at 24 MHz, and the firmware's audio libraries were built
// knowing it: they turn mach_absolute_time() into seconds with a constant, 1/24000000, where
// other code asks mach_timebase_info. Where the guest's clock has another rate (the host's
// counter: 13, 19.2, 24, 38.4 or 1000 MHz) the two disagree. The haptic synthesizer takes its own
// time from the constant and an event's from the timebase: at 13 MHz every event is in its
// future, and none ever plays. The constants, literals each library keeps one of, get the
// clock's rate, in this process's copy of the pages (its children inherit it). The addresses
// are the known cache's, the literals of these values that the code next to them converts a
// time with; where one holds another value the cache is another, and none is touched. Not a
// patch of fwprep's (codePatches): the value is the device's that runs the system, and a
// cache may be prepared on another machine.
enum class CacheLayout { phone, mini, air };

void set_counter_rate(CacheLayout layout) {
  // The first of each three is the phone's cache's address, then the iPad mini's and the
  // iPad Air's (the mini's, but for four images that lie elsewhere in the Air's cache).
  auto at = [layout](uint64_t phone, uint64_t mini, uint64_t air) {
    return layout == CacheLayout::phone ? phone : layout == CacheLayout::mini ? mini : air;
  };
  constexpr double kPhoneRate = 24000000.0;
  const double rate = static_cast<double>(commpage::frequency());
  if (rate == kPhoneRate) return;
  const uint64_t kSecondsPerTick[] = {
      0x19F1C62F0,  // AudioToolboxCore
      0x1B2551B70,  // AudioToolbox (the haptic server and its synthesizer)
      0x1C1260F88,  // AVFAudio
      0x206EEF170,  // libAudioDSP
      0x20DB734B0,  // PHASE
      0x2265294A8,  // libEmbeddedSystemAUs
      at(0x22BEA84B8, 0x22BCEE4B8, 0x22BCEE4B8),  // CoreAudio
      at(0x22C2318F8, 0x22C0778F8, 0x22C0778F8),  // VoiceProcessor
      at(0x22C306EC0, 0x22C14CEC0, 0x22C14CEC0),  // CoreHaptics
      at(0x24BC61C90, 0x24B982C90, 0x24C78EC90),  // CoreMIDI
      at(0x2833A3D10, 0x267F20D10, 0x2839C2D10),  // GameControllerServer
      at(0x2C69B7320, 0x2C5C62320, 0x2C72B2320),  // libAudioDSPCore
  };
  const uint64_t kTicksPerSecond[] = {
      0x19F1C5EF0,  // AudioToolboxCore
      0x1B2551A20,  // AudioToolbox
      0x1C1260F90,  // AVFAudio
      0x206EEFDD0,  // libAudioDSP
      0x2070822E8,  // AudioDSPGraph
      0x20DB73500,  // PHASE
      0x226528FE8,  // libEmbeddedSystemAUs
      at(0x22BEA82F8, 0x22BCEE2F8, 0x22BCEE2F8),  // CoreAudio
      at(0x22C231B98, 0x22C077B98, 0x22C077B98),  // VoiceProcessor
      at(0x2C0DB7CD8, 0x2C0429CD8, 0x2C1330CD8),  // caulk
  };
  auto holds = [](uint64_t addr, double v) {
    return vm::range_in_guest(addr, sizeof v) && !vm::is_free(addr, sizeof v) &&
           memcmp(reinterpret_cast<void*>(addr), &v, sizeof v) == 0;
  };
  bool known = true;
  for (uint64_t a : kSecondsPerTick) known = known && holds(a, 1 / kPhoneRate);
  for (uint64_t a : kTicksPerSecond) known = known && holds(a, kPhoneRate);
  if (!known) {
    logf("ikernel: the cache's audio libraries are not the ones known: their clock stays at 24 MHz");
    return;
  }
  auto put = [](uint64_t addr, double v) {
    if (!vm::write_code(addr, &v, sizeof v))
      fatal("cache constant at %#llx: %s", (unsigned long long)addr, strerror(errno));
  };
  for (uint64_t a : kSecondsPerTick) put(a, 1 / rate);
  for (uint64_t a : kTicksPerSecond) put(a, rate);
}

constexpr uint32_t kSvcInsn = 0xD4001001u;           // svc #0x80
constexpr uint32_t kMrsTpidrMask = 0xFFFFFFE0u;
constexpr uint32_t kMrsTpidrEl0 = 0xD53BD040u;       // mrs xN, tpidr_el0
constexpr uint32_t kMovFromXzr = 0xAA1F03E0u;        // mov xN, xzr

bool encode_b(uint64_t from, uint64_t to, uint32_t* out) {
  int64_t delta = static_cast<int64_t>(to - from);
  if ((delta & 3) != 0) return false;
  int64_t rel = delta >> 2;
  if (rel < -(1LL << 25) || rel >= (1LL << 25)) return false;
  *out = 0x14000000u | (static_cast<uint32_t>(rel) & 0x03FFFFFFu);
  return true;
}

bool is_safe_svc_next(uint32_t next) {
  return next == 0xD65F03C0u ||                      // ret
         next == 0xD65F0FFFu ||                      // retab
         next == 0xD65F0BFFu ||                      // retaa
         (next & 0xFF00001Fu) == 0x54000003u ||      // b.lo
         (next & 0xFF00001Fu) == 0x54000002u;        // b.hs
}

// Finds a free guest range of `len` bytes in the shared region within ARM64 `b` range
// (±120 MiB) of every address in [lo, hi).
uint64_t alloc_trampoline_near(uint64_t lo, uint64_t hi, uint64_t len,
                               uint64_t floor = vm::kSharedRegionBase) {
  constexpr uint64_t kMaxSpan = 0x07800000ull;  // 120 MiB (< 128 MiB B limit)
  uint64_t up_start = vm::round_up(hi);
  uint64_t up_end = lo + kMaxSpan;
  if (up_start < floor) up_start = floor;
  for (uint64_t a = up_start; a + len <= up_end && a + len <= vm::kNestingStart; a += vm::kPage) {
    if (vm::is_free(a, len)) return a;
  }
  uint64_t dn_end = hi > kMaxSpan ? hi - kMaxSpan : floor;
  if (dn_end < floor) dn_end = floor;
  uint64_t dn_start = vm::round_down(lo);
  if (dn_start >= len + dn_end) {
    for (uint64_t a = dn_start - len; a >= dn_end; a -= vm::kPage) {
      if (vm::is_free(a, len)) return a;
      if (a < dn_end + vm::kPage) break;
    }
  }
  return 0;
}

// Builds a userspace fast-svc trampoline page at `tramp` (size `tramp_len`) for `sites`.
// Layout:
//   +0x00..+0x17: shared 6-insn dispatcher (saves x15, loads pc_table[i] into fast_uc.pc, br host)
//   +0x18..+0x1F: .quad &idroid_fast_svc_entry
//   +0x20..      : N * 16-byte per-site thunks (mrs x17,tpidr_el0; str x16,[x17,#72]; movz x16,#i; b +0)
//   +pc_table_off: N * 8-byte return PCs (sites[i] + 4)
bool emit_svc_trampoline(uint64_t tramp, uint64_t tramp_len, const std::vector<uint64_t>& sites) {
  if (sites.empty() || sites.size() > 65535) return false;
  uint64_t pc_table_off = 0x20 + sites.size() * 16;
  uint64_t need = pc_table_off + sites.size() * 8;
  if (need > tramp_len || pc_table_off - 4 >= (1ull << 20)) return false;

  void* mem = mmap(reinterpret_cast<void*>(tramp), tramp_len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (mem == MAP_FAILED) return false;

  auto* w = reinterpret_cast<uint32_t*>(tramp);
  constexpr uint32_t kOffTmp15 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x15));
  constexpr uint32_t kOffTmp16 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x16));
  constexpr uint32_t kOffFastPc = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, fast_uc) +
                                                        __builtin_offsetof(ucontext_t, uc_mcontext) +
                                                        __builtin_offsetof(mcontext_t, pc));
  uint32_t imm_adr = static_cast<uint32_t>(pc_table_off - 4);
  w[0] = 0xF9000000u | ((kOffTmp15 / 8) << 10) | (17u << 5) | 15u;  // str x15, [x17, #TH_TMP15]
  w[1] = 0x10000000u | ((imm_adr & 3u) << 29) | (((imm_adr >> 2) & 0x7FFFFu) << 5) | 15u;  // adr x15, pc_table
  w[2] = 0xF87079F0u;  // ldr x16, [x15, x16, lsl #3]
  w[3] = 0xF9000000u | ((kOffFastPc / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_FAST_PC]
  w[4] = 0x58000000u | (2u << 5) | 16u;  // ldr x16, [pc, #8] (+0x18)
  w[5] = 0xD61F0200u;  // br x16
  uint64_t host_entry = reinterpret_cast<uint64_t>(&idroid_fast_svc_entry);
  memcpy(reinterpret_cast<void*>(tramp + 0x18), &host_entry, 8);

  for (size_t i = 0; i < sites.size(); ++i) {
    uint64_t t_addr = tramp + 0x20 + i * 16;
    uint32_t* tw = reinterpret_cast<uint32_t*>(t_addr);
    tw[0] = kMrsTpidrEl0 | 17u;  // mrs x17, tpidr_el0
    tw[1] = 0xF9000000u | ((kOffTmp16 / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_TMP16]
    tw[2] = 0xD2800000u | (static_cast<uint32_t>(i) << 5) | 16u;  // movz x16, #i
    if (!encode_b(t_addr + 12, tramp, &tw[3])) {
      munmap(mem, tramp_len);
      return false;
    }
    uint64_t ret_pc = sites[i] + 4;
    memcpy(reinterpret_cast<void*>(tramp + pc_table_off + i * 8), &ret_pc, 8);
  }

  __builtin___clear_cache(reinterpret_cast<char*>(tramp), reinterpret_cast<char*>(tramp + tramp_len));
  if (mprotect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) {
    munmap(mem, tramp_len);
    return false;
  }
  vm::mark(tramp, tramp_len, true);
  return true;
}

void patch_pages_words(std::vector<std::pair<uint64_t, uint32_t>>& patches) {
  if (patches.empty()) return;
  std::sort(patches.begin(), patches.end());
  uint8_t page_buf[vm::kPage];
  for (size_t i = 0; i < patches.size();) {
    uint64_t page = vm::round_down(patches[i].first);
    memcpy(page_buf, reinterpret_cast<const void*>(page), vm::kPage);
    size_t j = i;
    while (j < patches.size() && vm::round_down(patches[j].first) == page) {
      uint64_t off = patches[j].first - page;
      memcpy(page_buf + off, &patches[j].second, 4);
      ++j;
    }
    if (!vm::write_code(page, page_buf, vm::kPage))
      fatal("fast-svc patch page %#llx: %s", (unsigned long long)page, strerror(errno));
    i = j;
  }
}

// Rewrites `mrs xN, tpidr_el0` -> `mov xN, xzr` (so TPIDR_EL0 can hold ThreadHost* in
// guest mode) and redirects `svc #0x80` in libsystem_kernel.dylib and in-cache dyld to
// userspace trampolines, bypassing seccomp/SIGSYS on >99% of guest traps.
void patch_shared_cache_fast_svc() {
  const uint64_t base = g_cache.base;
  if (!base) return;
  uint32_t images[2];  // imagesOffset, imagesCount
  memcpy(images, reinterpret_cast<const void*>(base + 0x1c0), sizeof images);
  if (images[1] > 20000) return;

  std::vector<std::pair<uint64_t, uint32_t>> word_patches;
  size_t total_svc = 0, total_tpidr = 0;

  for (uint32_t idx = 0; idx < images[1]; ++idx) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    memcpy(&info, reinterpret_cast<const void*>(base + images[0] + idx * sizeof info), sizeof info);
    const char* name = reinterpret_cast<const char*>(base + info.path_offset);
    bool do_svc = (strcmp(name, "/usr/lib/system/libsystem_kernel.dylib") == 0 ||
                   strcmp(name, "/usr/lib/dyld") == 0 ||
                   strcmp(name, "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit") == 0 ||
                   strcmp(name, "/System/Library/Frameworks/IOKit.framework/IOKit") == 0);
    bool do_tpidr = do_svc ||
                    strcmp(name, "/usr/lib/system/libsystem_malloc.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libdispatch.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libsystem_pthread.dylib") == 0;
    if (!do_svc && !do_tpidr) continue;

    uint32_t mh[8];
    memcpy(mh, reinterpret_cast<const void*>(info.address), sizeof mh);
    if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) continue;
    const uint8_t* cmds = reinterpret_cast<const uint8_t*>(info.address + 32);

    std::vector<uint64_t> svc_sites;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
      uint32_t cmd = rd<uint32_t>(cmds + at), len = rd<uint32_t>(cmds + at + 4);
      if (len < 8 || len > mh[5] - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64
        uint32_t initprot = rd<uint32_t>(cmds + at + 60);
        uint32_t nsects = rd<uint32_t>(cmds + at + 64);
        if (initprot & 4) {
          for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80ull <= len; ++s) {
            const uint8_t* sect = cmds + at + 72 + s * 80;
            uint64_t saddr = rd<uint64_t>(sect + 32);
            uint64_t ssize = rd<uint64_t>(sect + 40);
            uint32_t sflags = rd<uint32_t>(sect + 64);
            if (!(sflags & 0x80000400u) || ssize < 4) continue;
            const auto* w = reinterpret_cast<const uint32_t*>(saddr);
            uint64_t nw = ssize / 4;
            for (uint64_t i = 0; i < nw; ++i) {
              uint32_t insn = w[i];
              if (do_tpidr && (insn & kMrsTpidrMask) == kMrsTpidrEl0) {
                word_patches.emplace_back(saddr + i * 4, kMovFromXzr | (insn & 31u));
                ++total_tpidr;
              } else if (do_svc && insn == kSvcInsn && i + 1 < nw && is_safe_svc_next(w[i + 1])) {
                // Keep sigreturn (184) and indirect syscall (0) on the SIGSYS path so Linux's
                // rt_sigreturn restores all 31 GPRs (including live x17), FPCR/FPSR, and uc_sigmask.
                uint32_t prev = i > 0 ? w[i - 1] : 0;
                bool skip_fast = (prev == 0xD2801710u || prev == 0x52801710u ||  // movz x16/w16, #184
                                  prev == 0xD2800010u || prev == 0x52800010u);   // movz x16/w16, #0
                if (!skip_fast) svc_sites.push_back(saddr + i * 4);
              }
            }
          }
        }
      }
      at += len;
    }

    if (!svc_sites.empty()) {
      uint64_t tramp_len = vm::round_up(0x20 + svc_sites.size() * 24);
      uint64_t tramp = alloc_trampoline_near(svc_sites.front(), svc_sites.back() + 4, tramp_len);
      if (tramp && emit_svc_trampoline(tramp, tramp_len, svc_sites)) {
        if (g_nro_ranges < kMaxRoRanges) {
          g_ro_ranges[g_nro_ranges++] = {tramp, tramp + tramp_len};
        } else {
          g_cache_overflow = true;
        }
        for (size_t i = 0; i < svc_sites.size(); ++i) {
          uint32_t b_insn = 0;
          if (encode_b(svc_sites[i], tramp + 0x20 + i * 16, &b_insn)) {
            word_patches.emplace_back(svc_sites[i], b_insn);
            ++total_svc;
          }
        }
      }
    }
  }

  patch_pages_words(word_patches);
  ILOG(kLoad, "fast-svc: patched %zu svc + %zu tpidr_el0 sites in shared cache", total_svc, total_tpidr);
}

}  // namespace

namespace {
struct KnownFile { uint64_t dev, ino; char path[512]; };
KnownFile g_known[16];
int g_nknown;
}  // namespace

void register_file(uint64_t dev, uint64_t ino, const char* guest_path) {
  if (g_nknown < 16) {
    g_known[g_nknown] = {dev, ino, {}};
    snprintf(g_known[g_nknown].path, sizeof g_known[0].path, "%s", guest_path);
    ++g_nknown;
  }
}

const char* known_path(uint64_t dev, uint64_t ino) {
  for (int i = 0; i < g_nknown; ++i)
    if (static_cast<uint32_t>(g_known[i].dev) == static_cast<uint32_t>(dev) && g_known[i].ino == ino)
      return g_known[i].path;
  return nullptr;
}

int32_t cpu_subtype() { return g_cache_name == kArm64eX1 ? 12 : 2; }

const char* shared_cache_dir() {
  // iOS keeps the cache in the OS cryptex; watchOS keeps it on System; macOS uses System/Library/dyld.
  static const char* const kDirs[] = {
      "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld",
      "/System/Cryptexes/OS/System/Library/dyld",
      "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
      "/System/Library/Caches/com.apple.dyld",
  };
  static const char* found = nullptr;
  if (found) return found;
  for (const char* d : kDirs) {
    char guest[path::kMax], host[path::kMax];
    for (const char* name : {kArm64e, kArm64eX1}) {
      snprintf(guest, sizeof guest, "%s/%s", d, name);
      if (path::resolve(guest, true, host) == 0 && access(host, R_OK) == 0) {
        g_cache_name = name;
        return found = d;
      }
    }
  }
  return found = kDirs[0];
}

void map_shared_cache(const char* guest_dir) {
  g_nknown = 0;
  g_cache = SharedCache{};
  g_nwr_files = 0;
  g_nwr_maps = 0;
  g_nro_ranges = 0;
  g_cache_ready = false;
  g_cache_overflow = false;
  snprintf(g_cache_dir, sizeof g_cache_dir, "%s", guest_dir);
  char host[path::kMax];
  if (path::resolve(guest_dir, true, host) != 0) fatal("cache dir %s", guest_dir);
  DIR* d = opendir(host);
  if (!d) fatal("cache dir %s: %s", host, strerror(errno));
  char main_path[path::kMax];
  snprintf(main_path, sizeof main_path, "%s/%s", host, g_cache_name);
  CacheTLS tls;
  map_cache_file(main_path, true, tls);
  if (!g_cache.base) fatal("no shared cache at %s", main_path);
  while (dirent* e = readdir(d)) {
    if (!is_subcache(e->d_name)) continue;
    char p[path::kMax];
    snprintf(p, sizeof p, "%s/%s", host, e->d_name);
    map_cache_file(p, false, tls);
  }
  closedir(d);
  // Match fwprep's 24B156 UUIDs. QuartzCore is shared, but some audio
  // literals moved with their images in the iPad cache.
  if (g_cache_name == kArm64e && identity::ios()) {
    char uuid[33];
    cache_uuid_hex(uuid);
    bool mini = strcmp(uuid, "a9b5c49dec3a39079f126fb734da05a1") == 0;
    // The iPad Air's (iPad16,8): QuartzCore where the others have it, the audio literals
    // the mini's but for four.
    bool air = strcmp(uuid, "48b8dda9d04330a9bbd228cd4fef91d8") == 0;
    // The iPhone 14 Plus's cache (50317d8e…) is laid out as the iPhone 14's (2031cc2c…).
    if (mini || air || strcmp(uuid, "2031cc2ca338374fac86d04d7e4b2b5c") == 0 ||
        strcmp(uuid, "50317d8edd1b3226985df060333cf2b0") == 0) {
      if (gpu::present()) restore_metal_compositor();
      set_counter_rate(mini ? CacheLayout::mini : air ? CacheLayout::air : CacheLayout::phone);
    }
  } else if (g_cache_name == kArm64e && gpu::present() && !identity::mac()) {
    restore_replaced_words(host);
  }
  // All subcaches must be mapped before checking the fallback sites.
  if (!tls.deferred.empty()) {
    std::vector<std::pair<uint64_t, uint32_t>> patches;
    patches.reserve(tls.deferred.size());
    for (uint64_t site : tls.deferred) {
      const uint64_t pc = site >> 5;
      const uint32_t reg = site & 31;
      auto contains = [pc](vm::Range r) { return pc >= r.lo && pc + 4 <= r.hi; };
      if ((pc & 3) || reg == 31 || !std::any_of(tls.executable.begin(), tls.executable.end(), contains) ||
          *reinterpret_cast<const uint32_t*>(pc) != (0xAA1203E0u | reg))
        fatal("mismatched TLS read at %#llx", (unsigned long long)pc);
      patches.emplace_back(pc, 0xD420FC00u | (reg << 5));
    }
    patch_pages_words(patches);
    ILOG(kLoad, "shared cache: %zu software TLS reads", patches.size());
  }
  patch_shared_cache_fast_svc();
  make_dynamic_region(guest_dir);
  if (g_cache.dynamic_offset && g_cache.dynamic_size) {
    uint64_t daddr = g_cache.base + g_cache.dynamic_offset;
    uint64_t dlen = vm::round_up(g_cache.dynamic_size);
    if ((daddr & (vm::kPage - 1)) == 0 && g_nro_ranges < kMaxRoRanges) {
      g_ro_ranges[g_nro_ranges++] = {daddr, daddr + dlen};
    } else {
      g_cache_overflow = true;
    }
  }
  if (!g_cache_overflow && g_nro_ranges > 0) {
    std::sort(g_ro_ranges, g_ro_ranges + g_nro_ranges,
              [](const vm::Range& a, const vm::Range& b) { return a.lo < b.lo; });
    int merged = 0;
    for (int i = 0; i < g_nro_ranges; ++i) {
      if (merged > 0 && g_ro_ranges[i].lo <= g_ro_ranges[merged - 1].hi) {
        if (g_ro_ranges[i].hi > g_ro_ranges[merged - 1].hi)
          g_ro_ranges[merged - 1].hi = g_ro_ranges[i].hi;
      } else {
        g_ro_ranges[merged++] = g_ro_ranges[i];
      }
    }
    g_nro_ranges = merged;
    bool overlap = false;
    for (int m = 0; m < g_nwr_maps && !overlap; ++m) {
      uint64_t mlo = g_wr_maps[m].addr, mhi = mlo + vm::round_up(g_wr_maps[m].size);
      for (int r = 0; r < g_nro_ranges; ++r) {
        if (mlo < g_ro_ranges[r].hi && g_ro_ranges[r].lo < mhi) { overlap = true; break; }
      }
    }
    if (!overlap) {
      vm::set_ro_cache_ranges(g_ro_ranges, g_nro_ranges);
      g_cache_ready = true;
    }
  }
  ILOG(kLoad, "shared cache base %#llx size %#llx dyld %#llx entry %#llx (ro %d ranges, wr %d maps/%d files)",
       (unsigned long long)g_cache.base, (unsigned long long)g_cache.size,
       (unsigned long long)g_cache.dyld_mh, (unsigned long long)g_cache.dyld_entry,
       g_nro_ranges, g_nwr_maps, g_nwr_files);
}

void reset_and_map_shared_cache(const char* guest_dir) {
  if (g_cache_ready && !vm::ro_cache_dirty() && strcmp(guest_dir, g_cache_dir) == 0) {
    vm::reset_keeping(g_ro_ranges, g_nro_ranges);
    g_nknown = 0;
    register_file(g_cache.dev, g_cache.ino, cache_guest_path());
    for (int f = 0; f < g_nwr_files; ++f) {
      int fd = open(g_wr_files[f], O_RDONLY | O_CLOEXEC);
      if (fd < 0) fatal("open %s: %s", g_wr_files[f], strerror(errno));
      for (int m = 0; m < g_nwr_maps; ++m) {
        if (g_wr_maps[m].file_idx != f) continue;
        const WrMap& wm = g_wr_maps[m];
        void* r = mmap(reinterpret_cast<void*>(wm.addr), wm.size, to_host_prot(wm.init_prot),
                       MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(wm.file_off));
        if (r == MAP_FAILED)
          fatal("remap %s @%#llx: %s", g_wr_files[f], (unsigned long long)wm.addr, strerror(errno));
        vm::mark(wm.addr, wm.size, true);
      }
      close(fd);
    }
    ILOG(kLoad, "shared cache reused (%d ro ranges kept, %d wr maps from %d files)",
         g_nro_ranges, g_nwr_maps, g_nwr_files);
    return;
  }
  vm::reset();
  vm::clear_ro_cache_dirty();
  map_shared_cache(guest_dir);
}

void rewrite_tpidrro(uint64_t addr, uint64_t len) {
  // TPIDRRO_EL0 is independent of x18. Use small nearby code blocks, as fwprep
  // does for the shared cache. TPIDR_EL0 reads in guest code still report CPU 0.
  auto* w = reinterpret_cast<uint32_t*>(addr);
  uint64_t n = len / 4, hits = 0;
  std::vector<uint64_t> sites;
  for (uint64_t i = 0; i < n; ++i) {
    if ((w[i] & 0xFFFFFFE0u) == 0xD53BD060u) {
      if ((w[i] & 31) == 31) w[i] = 0xD503201Fu;
      else sites.push_back(addr + i*4);
      ++hits;
    } else if ((w[i] & kMrsTpidrMask) == kMrsTpidrEl0) {
      w[i] = kMovFromXzr | (w[i] & 31);
      ++hits;
    }
  }
  for (size_t begin = 0; begin < sites.size();) {
    size_t end = begin + 1;
    while (end < sites.size() && sites[end] - sites[begin] < (64ull << 20)) ++end;
    const uint64_t bytes = vm::round_up((end - begin) * 12);
    uint64_t at = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
      at = alloc_trampoline_near(sites[begin], sites[end-1]+4, bytes, vm::kGuestLo);
      if (!at || vm::claim(at, bytes)) break;
      at = 0;
    }
    if (at) {
      void* memory = mmap(reinterpret_cast<void*>(at), bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
      if (memory == MAP_FAILED) { vm::release(at, bytes); at = 0; }
    }
    for (size_t i = begin; i < end; ++i) {
      auto* site = reinterpret_cast<uint32_t*>(sites[i]);
      const uint32_t rt = *site & 31;
      const uint64_t target = at + (i-begin)*12;
      uint32_t forward = 0, backward = 0;
      if (at && encode_b(sites[i], target, &forward) && encode_b(target+8, sites[i]+4, &backward)) {
        auto* code = reinterpret_cast<uint32_t*>(target);
        code[0] = kMrsTpidrEl0 | rt;
        code[1] = 0xF9400800u | (rt<<5) | rt;  // ThreadHost.tsd at offset 16
        code[2] = backward;
        *site = forward;
      } else {
        *site = 0xD420FC00u | (rt<<5);  // software TLS read when no nearby range is free
      }
    }
    if (at) {
      __builtin___clear_cache(reinterpret_cast<char*>(at), reinterpret_cast<char*>(at+bytes));
      mprotect(reinterpret_cast<void*>(at), bytes, PROT_READ | PROT_EXEC);
    }
    begin = end;
  }
  if (hits) {
    __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + len));
    ILOG(kLoad, "rewrote %llu tpidr reads at %#llx", (unsigned long long)hits, (unsigned long long)addr);
  }
}

static int map_macho(const char* guest_path, uint32_t filetype, Image* out, bool scripts = false) {
  char host[path::kMax];
  if (int e = path::resolve(guest_path, true, host)) return e;
  int fd = open(host, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return darwin::err(errno);
  struct stat st;
  if (fstat(fd, &st)) { int e = errno; close(fd); return darwin::err(e); }
  if (!S_ISREG(st.st_mode)) { close(fd); return darwin::EACCES_; }
  uint64_t base = 0, limit = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
  uint8_t fat[8];
  ssize_t prefix = pread(fd, fat, sizeof fat, 0);
  if (!out && scripts && prefix >= 2 && fat[0] == '#' && fat[1] == '!') {
    close(fd);
    return 0;
  }
  if (prefix == sizeof fat) {
    uint32_t magic = be32(fat);
    if (magic == 0xCAFEBABE || magic == 0xCAFEBABF) {
      bool wide = magic == 0xCAFEBABF;
      uint32_t n = be32(fat + 4), entsize = wide ? 32 : 20;
      std::vector<uint8_t> arch(entsize);
      bool found = false;
      // Universal Mac binaries can carry both arm64 and arm64e. Keep the first
      // usable arm64 slice as a fallback while looking for the native arm64e one.
      const uint64_t file_size = limit;
      for (uint32_t i = 0; i < n; ++i) {
        if (pread(fd, arch.data(), entsize, 8 + static_cast<off_t>(i) * entsize) !=
            static_cast<ssize_t>(entsize))
          break;
        if (be32(arch.data()) != 0x0100000C) continue;
        uint64_t off = wide ? be64(arch.data() + 8) : be32(arch.data() + 8);
        uint64_t size = wide ? be64(arch.data() + 16) : be32(arch.data() + 12);
        bool arm64e = (be32(arch.data() + 4) & 0x00ffffff) == 2;
        if ((!found || arm64e) && off <= file_size && size <= file_size - off) {
          base = off;
          limit = size;
          found = true;
          if (arm64e || !identity::mac()) break;
        }
      }
      if (!found) { close(fd); return 8; }
      ILOG(kLoad, "fat %s: slice at %#llx+%#llx", guest_path, (unsigned long long)base,
           (unsigned long long)limit);
    }
  }
  uint8_t hdr[macho::kHeaderSize];
  if (limit < macho::kHeaderSize ||
      pread(fd, hdr, sizeof hdr, static_cast<off_t>(base)) != sizeof hdr) {
    close(fd);
    return 8;  // ENOEXEC
  }
  const macho::Header header = macho::parse_header(hdr);
  if (header.magic != macho::kMagic64 || header.cputype != macho::kCpuTypeArm64 ||
      header.filetype != filetype) {
    close(fd);
    return 8;  // ENOEXEC
  }
  // The header states the command table's size; it has to be in the slice, and the
  // commands inside it (XNU checks both before it reads any command).
  uint32_t ncmds = header.ncmds, sizeofcmds = header.sizeofcmds;
  if (!macho::commands_in_file(sizeofcmds, limit)) {
    close(fd);
    return 8;  // ENOEXEC
  }
  std::vector<uint8_t> command_bytes(sizeofcmds);
  uint8_t* cmds = command_bytes.data();
  if (pread(fd, cmds, sizeofcmds, static_cast<off_t>(base) + macho::kHeaderSize) !=
      static_cast<ssize_t>(sizeofcmds)) { close(fd); return 8; }
  if (!out) {
    close(fd);
    for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
      uint32_t cmd;
      uint32_t bytes = macho::command_at(cmds, sizeofcmds, off, &cmd);
      if (!bytes) return 8;
      off += bytes;
    }
    return 0;
  }
  uint64_t mh = 0, entry = 0;
  uint32_t platform = 2;
  const long host_page = sysconf(_SC_PAGESIZE);
  // dyld is linked at 0: slide it to a free range above the executable, as XNU does.
  uint64_t slide = 0, dyld_tramp = 0;
  if (filetype == 7) {
    uint64_t total = 0;
    for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
      uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
      if (!size) { close(fd); return 8; }
      if (cmd == 0x19 /* LC_SEGMENT_64 */) {
        if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
        uint64_t end = rd<uint64_t>(cmds + off + 24) + rd<uint64_t>(cmds + off + 32);
        if (end > total) total = end;
      }
      off += size;
    }
    uint64_t aligned_total = vm::round_up(total);
    slide = vm::allocate(aligned_total + vm::kPage, 0x104000000ull);
    if (!slide) { close(fd); return 12; }
    dyld_tramp = slide + aligned_total;
  }
  // Reserve later segments before allocating TLS code beside __TEXT.
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
    if (!size) { close(fd); return 8; }
    if (cmd == 0x19 && size >= 72) {
      const uint64_t start = rd<uint64_t>(cmds+off+24) + slide;
      const uint64_t length = rd<uint64_t>(cmds+off+32);
      if (length && start >= vm::kGuestLo) {
        if (!vm::range_in_guest(start, length)) { close(fd); return 8; }
        vm::mark(start, length, true);
      }
    }
    off += size;
  }
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    uint32_t cmd, size = macho::command_at(cmds, sizeofcmds, off, &cmd);
    if (!size) { close(fd); return 8; }
    if (cmd == 0x32 /* LC_BUILD_VERSION */ && size >= 12) {
      platform = rd<uint32_t>(cmds + off + 8);
    }
    if (cmd == 0x5 /* LC_UNIXTHREAD */ && size >= 16 + 34 * 8 /* flavor, count, ARM_THREAD_STATE64 */ &&
        rd<uint32_t>(cmds + off + 8) == 6 /* ARM_THREAD_STATE64 */) {
      entry = rd<uint64_t>(cmds + off + 16 + 32 * 8) + slide;  // pc after x0..x28, fp, lr, sp
    }
    if (cmd == 0x19 /* LC_SEGMENT_64 */) {
      if (size < 72 /* sizeof(segment_command_64) */) { close(fd); return 8; }
      const uint8_t* c = cmds + off;
      char name[17] = {};
      memcpy(name, c + 8, 16);
      uint64_t vmaddr = rd<uint64_t>(c + 24) + slide, vmsize = rd<uint64_t>(c + 32);
      uint64_t fileoff = rd<uint64_t>(c + 40), filesize = rd<uint64_t>(c + 48);
      uint32_t initprot = rd<uint32_t>(c + 60);
      if (vmsize && vmaddr >= vm::kGuestLo) {
        if (!vm::range_in_guest(vmaddr, vmsize)) { close(fd); return 8; }
        // Older dyld asks TASK_DYLD_INFO for its initial image list before
        // it publishes the shared cache's list via proc_set_dyld_images.
        if (filetype == 7 && !strncmp(name, "__DATA", 6)) {
          const uint32_t sections = rd<uint32_t>(c + 64);
          if (sections > (size - 72) / 80) { close(fd); return 8; }
          for (uint32_t j = 0; j < sections; ++j) {
            const uint8_t* section = c + 72 + 80 * j;
            if (memcmp(section, "__all_image_info", 16) != 0) continue;
            const uint64_t addr = rd<uint64_t>(section + 32);
            const uint64_t bytes = rd<uint64_t>(section + 40);
            if (addr < vmaddr - slide || bytes > vmsize || addr - (vmaddr - slide) > vmsize - bytes || bytes > UINT32_MAX) {
              close(fd);
              return 8;
            }
            out->image_info = addr + slide;
            out->image_info_size = static_cast<uint32_t>(bytes);
          }
        }
        uint64_t mapped = 0;
        if (filesize) {
          if (base && (fileoff > limit || filesize > limit - fileoff)) { close(fd); return 8; }
          mapped = (filesize + host_page - 1) & ~(host_page - 1);
          int prot = to_host_prot(initprot) | (initprot ? PROT_READ : 0);
          void* r = mmap(reinterpret_cast<void*>(vmaddr), mapped, prot | PROT_WRITE,
                         MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(base + fileoff));
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
          if (mapped > filesize) memset(reinterpret_cast<void*>(vmaddr + filesize), 0, mapped - filesize);
          if (initprot & 4) {
            rewrite_tpidrro(vmaddr, filesize);
            // write_code restores permissions a whole guest page at a time.
            // A short segment can end on a 4 KiB host boundary inside one.
            if (!fileoff && prot == (PROT_READ | PROT_EXEC) && vmaddr == vm::round_down(vmaddr))
              isa_compat::note_image(vmaddr, mapped == vm::round_down(mapped) ? filesize : vm::round_down(mapped));
            if (filetype == 7 && dyld_tramp) {
              // Rewrite standalone /usr/lib/dyld's svc #0x80 sites to the adjacent trampoline page.
              auto* w = reinterpret_cast<uint32_t*>(vmaddr);
              uint64_t nw = filesize / 4;
              std::vector<uint64_t> sites;
              for (uint64_t k = 0; k + 1 < nw; ++k) {
                if (w[k] == kSvcInsn && is_safe_svc_next(w[k + 1])) sites.push_back(vmaddr + k * 4);
              }
              constexpr size_t kMaxOnePage = (vm::kPage - 0x20) / 24;
              if (!sites.empty() && sites.size() <= kMaxOnePage &&
                  emit_svc_trampoline(dyld_tramp, vm::kPage, sites)) {
                for (size_t k = 0; k < sites.size(); ++k) {
                  uint32_t b_insn = 0;
                  if (encode_b(sites[k], dyld_tramp + 0x20 + k * 16, &b_insn)) {
                    *reinterpret_cast<uint32_t*>(sites[k]) = b_insn;
                  }
                }
                __builtin___clear_cache(reinterpret_cast<char*>(vmaddr),
                                        reinterpret_cast<char*>(vmaddr + filesize));
                ILOG(kLoad, "fast-svc: patched %zu svc sites in dyld @%#llx", sites.size(),
                     (unsigned long long)dyld_tramp);
                dyld_tramp = 0;  // consumed
              }
            }
          }
          mprotect(r, mapped, prot);
          if (fileoff == 0) mh = vmaddr;
        }
        if (vmsize > mapped) {
          void* r = mmap(reinterpret_cast<void*>(vmaddr + mapped), vmsize - mapped,
                         to_host_prot(initprot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
        }
        vm::mark(vmaddr, vmsize, true);
        ILOG(kLoad, "exe %s %#llx+%#llx prot %u", name, (unsigned long long)vmaddr,
             (unsigned long long)vmsize, initprot);
      }
    }
    off += size;
  }
  close(fd);
  if (!mh) return 8;
  out->mh = mh;
  out->entry = entry;
  out->platform = platform;
  if (filetype == 2 && platform) g_platform = platform;
  const uint32_t dev = static_cast<uint32_t>(trap::volume_dev(host));
  register_file(dev, st.st_ino, guest_path);
  out->dev = dev;
  out->ino = st.st_ino;
  return 0;
}

// Reject a bad image while the calling process can still resume its old threads.
int check_executable(const char* guest_path, bool scripts) { return map_macho(guest_path, 2, nullptr, scripts); }
int map_executable(const char* guest_path, Image* out) { return map_macho(guest_path, 2, out); }
int map_dylinker(const char* guest_path, Image* out) { return map_macho(guest_path, 7, out); }

uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port) {
  // iOS: a 1 MiB main stack just below the shared region's neighbourhood; we take 8 MiB.
  constexpr uint64_t kSize = 8 << 20;
  constexpr uint64_t kTop = 0x170000000ull;
  uint64_t lo = kTop - kSize;
  if (!vm::is_free(lo - vm::kPage, kSize + vm::kPage)) fatal("stack range taken");
  vm::mark(lo - vm::kPage, kSize + vm::kPage, true);  // guard page stays PROT_NONE
  if (mmap(reinterpret_cast<void*>(lo), kSize, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("stack: %s", strerror(errno));
  *stack_lo = lo;
  *stack_hi = kTop;

  uint64_t rnd[6];
  getrandom(rnd, sizeof rnd, 0);
  char exec_apple[path::kMax + 32];
  snprintf(exec_apple, sizeof exec_apple, "executable_path=%s", guest_path);
  char apple[12][160];
  int napple = 0;
  snprintf(apple[napple++], 160, "ptr_munge=0x%llx", (unsigned long long)rnd[0]);
  snprintf(apple[napple++], 160, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx",
           (unsigned long long)kTop, (unsigned long long)kSize, (unsigned long long)lo, 0ull);
  snprintf(apple[napple++], 160, "executable_file=0x%llx,0x%llx", (unsigned long long)exe.dev,
           (unsigned long long)exe.ino);
  snprintf(apple[napple++], 160, "dyld_file=0x%llx,0x%llx", (unsigned long long)g_cache.dev,
           (unsigned long long)g_cache.ino);
  snprintf(apple[napple++], 160, "executable_cdhash=%040llx", 0ull);
  snprintf(apple[napple++], 160, "executable_boothash=%040llx", 0ull);
  snprintf(apple[napple++], 160, "arm64e_abi=os");
  snprintf(apple[napple++], 160, "th_port=0x%x", main_thread_port);
  snprintf(apple[napple++], 160, "stack_guard=0x%llx", (unsigned long long)(rnd[1] & ~0xFFull));
  snprintf(apple[napple++], 160, "malloc_entropy=0x%llx,0x%llx", (unsigned long long)rnd[2],
           (unsigned long long)rnd[3]);

  int nenv = 0;
  while (envp && envp[nenv]) ++nenv;

  // Strings at the top, then the pointer block below them. XNU packs the strings upward: the
  // executable path, then (from the next 8-byte boundary) argv and envp, then (from the next
  // boundary) the other apple strings, zeros after the last up to the top, which is 8-aligned.
  // Code that scans from the environment upward so finds the apple strings next, not the end of
  // the stack (QQ reads past its last environment string, looking for DYLD_INSERT_LIBRARIES).
  auto up8 = [](uint64_t v) { return (v + 7) & ~7ull; };
  uint64_t total = up8(strlen(exec_apple) + 1);
  for (int i = 0; i < argc; ++i) total += strlen(argv[i]) + 1;
  for (int i = 0; i < nenv; ++i) total += strlen(envp[i]) + 1;
  total = up8(total);
  for (int i = 0; i < napple; ++i) total += strlen(apple[i]) + 1;
  uint64_t at = kTop - up8(total);
  uint64_t sp = at;
  auto put_str = [&](const char* s) {
    size_t n = strlen(s) + 1;
    uint64_t here = at;
    memcpy(reinterpret_cast<void*>(here), s, n);
    at += n;
    return here;
  };
  const uint64_t exec_str = put_str(exec_apple);
  at = up8(at);
  uint64_t* ptrs = static_cast<uint64_t*>(alloca(sizeof(uint64_t) * (argc + nenv + napple + 8)));
  int np = 0;
  ptrs[np++] = exe.mh;
  ptrs[np++] = static_cast<uint64_t>(argc);
  for (int i = 0; i < argc; ++i) ptrs[np++] = put_str(argv[i]);
  ptrs[np++] = 0;
  for (int i = 0; i < nenv; ++i) ptrs[np++] = put_str(envp[i]);
  ptrs[np++] = 0;
  at = up8(at);
  ptrs[np++] = exec_str;
  for (int i = 0; i < napple; ++i) ptrs[np++] = put_str(apple[i]);
  ptrs[np++] = 0;
  sp &= ~15ull;
  sp -= np * 8;
  sp &= ~15ull;
  memcpy(reinterpret_cast<void*>(sp), ptrs, np * 8);
  return sp;
}

}  // namespace idroid::loader
