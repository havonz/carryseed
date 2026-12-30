// SPDX-License-Identifier: GPL-3.0-or-later

// sysctl: the values an iPhone 14 (iPhone14,7, D27AP, A15) on iOS 27.2.1 (24B156) reports,
// with host counts for CPUs and memory, and the device and system of the root (identity.h).
#include <sys/sysinfo.h>
#include <sys/auxv.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cstring>
#include <ctime>

#include "debuginfo.h"
#include "commpage.h"
#include "darwin.h"
#include "identity.h"
#include "loader.h"
#include "log.h"
#include "macho.h"
#include "vt.h"
#include "memobj.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {
Sys resolve4(const uint64_t* a);
Sys dnsquery(const uint64_t* a);
Sys net_mib(const int* name, unsigned n, uint64_t oldp, uint64_t oldlenp);
namespace {

namespace d = idroid::darwin;

enum class T { kStr, kI32, kI64, kOpaque };

struct Value {
  T type;
  const char* s = nullptr;
  int64_t i = 0;
  const void* p = nullptr;
  size_t len = 0;
};

using Getter = Value (*)();

struct Entry {
  const char* name;
  int oid[4];  // CTL_* numbers for the classic MIBs; {0} -> synthetic OID from the index
  Getter get;
};

int ncpu() { return static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)); }
int hwcap(unsigned long bit) { return (getauxval(AT_HWCAP) & bit) != 0 ? 1 : 0; }
int hwcap2(unsigned long bit) { return (getauxval(AT_HWCAP2) & bit) != 0 ? 1 : 0; }
int64_t memsize() {
  struct sysinfo si;
  sysinfo(&si);
  return static_cast<int64_t>(si.totalram) * si.mem_unit;
}

Value str(const char* s) { return {T::kStr, s}; }
Value i32(int64_t v) { return {T::kI32, nullptr, v}; }
Value i64(int64_t v) { return {T::kI64, nullptr, v}; }

struct timeval32x { int64_t sec; int32_t usec; int32_t pad; };
timeval32x g_boottime;
const timeval32x kZeroTimeval{};
// struct clockinfo: hz, tick (microseconds), tickadj, stathz, profhz, as XNU answers them.
const int32_t kClockrate[5] = {100, 10000, 0, 100, 100};

const Entry kEntries[] = {
    {"kern.ostype", {1, 1}, [] { return str("Darwin"); }},
    {"kern.osrelease", {1, 2}, [] { return str(identity::get().os_release); }},
    {"kern.osrevision", {1, 3}, [] { return i32(199506); }},
    {"kern.version", {1, 4}, [] { return str(loader::is_macos()
        ? "Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; root:xnu-13432.42.3~28/RELEASE_ARM64_T8103"
        : identity::get().kern_version); }},
    {"kern.maxvnodes", {1, 5}, [] { return i32(150000); }},
    {"kern.maxproc", {1, 6}, [] { return i32(2000); }},
    {"kern.maxfiles", {1, 7}, [] { return i32(150000); }},
    {"kern.argmax", {1, 8}, [] { return i32(1048576); }},
    {"kern.securelevel", {1, 9}, [] { return i32(0); }},
    {"kern.hostname", {1, 10}, [] { return str(loader::is_macos() ? "Mac" : identity::get().hostname); }},
    {"kern.hostid", {1, 11}, [] { return i32(0); }},
    // top, ps and process viewers turn tick counts into time with it.
    {"kern.clockrate", {1, 12}, [] { return Value{T::kOpaque, nullptr, 0, kClockrate, 20}; }},
    // NGROUPS_MAX. Darwin's sysconf(_SC_NGROUPS_MAX) reads it; apt sizes a group list with that
    // before it drops to _apt, and crashed (new gid_t[-1]) while the sysctl failed.
    {"kern.ngroups", {1, 18}, [] { return i32(16); }},
    {"kern.boottime", {1, 21}, [] { return Value{T::kOpaque, nullptr, 0, &g_boottime, 16}; }},
    {"kern.waketime", {0}, [] { return Value{T::kOpaque, nullptr, 0, &kZeroTimeval, 16}; }},
    {"kern.maxfilesperproc", {1, 29}, [] { return i32(10240); }},
    {"kern.maxprocperuid", {1, 30}, [] { return i32(1000); }},
    {"kern.usrstack64", {1, 59}, [] { return i64(0x170000000); }},
    {"kern.osversion", {1, 65}, [] { return str(loader::is_macos() ? "26B131" : identity::get().os_build); }},
    {"kern.osproductversion", {0}, [] { return str(identity::get().os_version); }},
    {"kern.osproductversioncompat", {0}, [] { return str(identity::get().os_version); }},
    {"kern.osreleasetype", {0}, [] { return str("User"); }},
    {"kern.secure_kernel", {0}, [] { return i32(1); }},
    // bluetoothd looks here whether to start its chip. There is none, and answered 0 it gives up
    // ("chip boot failure"), exits, and launchd starts it again, for as long as the system runs, with
    // securityd, runningboardd and its clients busy each time. In a virtual machine it stays, idle.
    // Where the GPU's host has VideoToolbox's paravirtual codecs, the other programs are told so
    // as vt::told_virtual() says: the Camera's recordings then come out of the Mac's encoder and
    // play, where told otherwise they did not (cameracaptured's VideoToolbox opens the service
    // all the same).
    {"kern.hv_vmm_present", {0}, [] {
       // visionOS's RealityEnvironment offers a virtual machine's environments alone (the
       // synthetic rooms of SystemEnvironments, which the firmware does not carry) and counts every
       // place and Seasons light Unavailable, the four the firmware ships among them: told what a
       // headset's XNU says, it opens them.
       if (identity::vision())
         return i32(strcmp(g_exe_path, "/Applications/RealityEnvironment.app/RealityEnvironment") != 0);
       if (!identity::ios()) return i32(0);
       if (strcmp(g_exe_path, "/usr/sbin/bluetoothd") == 0) return i32(1);
       return i32(vt::told_virtual());
     }},
    {"kern.willshutdown", {0}, [] { return i32(proc::will_shutdown()); }},
    {"kern.development", {0}, [] { return i32(0); }},
    {"kern.num_tasks", {0}, [] { return i32(4096); }},
    {"kern.num_threads", {0}, [] { return i32(20480); }},
    {"kern.wq_max_threads", {0}, [] { return i32(512); }},
    {"kern.uuid", {0}, [] { return str("2E2AB47B-9C29-3D5B-9F11-2F6E6C2C1A27"); }},
    {"kern.bootsessionuuid", {0}, [] { return str(proc::boot_session_uuid()); }},
    {"kern.osvariant_status", {0}, [] { return i64(0); }},
    {"kern.dyld_system_flags", {0}, [] { return i64(0); }},
    {"kern.monotonicclock", {0}, [] { return i32(1); }},
    // The RTC's clock, as CoreTime reads it: microseconds, and its resolution.
    {"kern.monotonicclock_usecs", {0}, [] {
       struct timespec ts;
       clock_gettime(CLOCK_REALTIME, &ts);
       return i64(int64_t{ts.tv_sec} * 1000000 + ts.tv_nsec / 1000);
     }},
    {"kern.monotonicclock_rate_usecs", {0}, [] { return i32(1); }},
    {"kern.tcsm_available", {0}, [] { return i32(0); }},
    {"kern.exclaves_status", {0}, [] { return i32(0xFF); }},  // EXCLAVES_STATUS_NOT_SUPPORTED
    {"kern.exclaves_relaxed_requirements", {0}, [] { return i32(1); }},
    {"kern.initproc_spawned", {0}, [] { return i32(1); }},
    {"kern.minimalboot", {0}, [] { return i32(0); }},
    {"kern.bootargs", {0}, [] { return str(identity::get().boot_args); }},
    {"kern.osbuildconfig", {0}, [] { return str("user"); }},
    {"kern.dyld_flags", {0}, [] { return i64(0); }},
    {"hw.osenvironment", {0}, [] { return str(""); }},
    {"hw.target", {0}, [] { return str(loader::is_macos() ? "J313AP" : identity::get().board); }},
    {"hw.jetsam_properties_product_type", {0}, [] { return str(loader::is_macos() ? "J313" : identity::get().target_type); }},
    {"hw.ephemeral_storage", {0}, [] { return i32(0); }},
    {"hw.features.allows_security_research", {0}, [] { return i32(0); }},
    {"security.mac.lockdown_mode_state", {0}, [] { return i32(0); }},
    {"security.mac.lockdown_mode_state_public", {0}, [] { return i32(0); }},
    {"kern.prng.user_reseed_count", {0}, [] { return i64(0); }},
    {"vm.ecc.enabled", {0}, [] { return i32(0); }},
    {"kern.bootobjectspath", {0}, [] { return str(""); }},
    {"kern.memorystatus_level", {0}, [] { return i32(proc::memorystatus_level()); }},
    {"hw.machine", {6, 1}, [] { return str(loader::is_macos() ? "arm64" : identity::get().machine); }},
    {"hw.model", {6, 2}, [] { return str(loader::is_macos() ? "MacBookAir10,1" : identity::get().board); }},
    {"hw.ncpu", {6, 3}, [] { return i32(ncpu()); }},
    {"hw.byteorder", {6, 4}, [] { return i32(1234); }},
    {"hw.physmem", {6, 5}, [] { return i32(memsize() > 0x7fffffff ? 0x7fffffff : memsize()); }},
    {"hw.usermem", {6, 6}, [] { return i32(memsize() > 0x7fffffff ? 0x7fffffff : memsize()); }},
    {"hw.pagesize", {6, 7}, [] { return i64(16384); }},
    {"hw.memsize", {6, 24}, [] { return i64(memsize()); }},
    {"hw.availcpu", {6, 25}, [] { return i32(ncpu()); }},
    {"hw.activecpu", {0}, [] { return i32(ncpu()); }},
    {"hw.physicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.physicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.logicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.logicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.cputype", {0}, [] { return i32(0x0100000C); }},
    {"hw.cpusubtype", {0}, [] { return i32(loader::cpu_subtype()); }},
    {"hw.cpu64bit_capable", {0}, [] { return i32(1); }},
    {"hw.cpufamily", {0}, [] { return i32(static_cast<int32_t>(loader::is_macos() ? 0x1b588bb3u : 0xda33d83du)); }},
    {"hw.cpusubfamily", {0}, [] { return i32(2); }},
    {"hw.cachelinesize", {0}, [] { return i64(128); }},
    {"hw.l1icachesize", {0}, [] { return i64(131072); }},
    {"hw.l1dcachesize", {0}, [] { return i64(65536); }},
    {"hw.l2cachesize", {0}, [] { return i64(4194304); }},
    {"hw.tbfrequency", {0}, [] { return i64(commpage::kFrequency); }},
    {"hw.pagesize32", {0}, [] { return i64(16384); }},
    {"hw.targettype", {0}, [] { return str(loader::is_macos() ? "J313" : identity::get().target_type); }},
    {"hw.product", {0}, [] { return str(loader::is_macos() ? "MacBookAir10,1" : identity::get().machine); }},
    {"hw.nperflevels", {0}, [] { return i32(1); }},
    {"hw.perflevel0.physicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.perflevel0.logicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.perflevel0.physicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.perflevel0.logicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.optional.arm64", {0}, [] { return i32(1); }},
    {"hw.optional.neon", {0}, [] { return i32(1); }},
    {"hw.optional.floatingpoint", {0}, [] { return i32(1); }},
    {"hw.optional.armv8_crc32", {0}, [] { return i32(hwcap(HWCAP_CRC32)); }},
    {"hw.optional.armv8_1_atomics", {0}, [] { return i32(hwcap(HWCAP_ATOMICS)); }},
    {"hw.optional.armv8_2_fhm", {0}, [] { return i32(hwcap(HWCAP_ASIMDFHM)); }},
    {"hw.optional.armv8_2_sha3", {0}, [] { return i32(hwcap(HWCAP_SHA3)); }},
    {"hw.optional.armv8_2_sha512", {0}, [] { return i32(hwcap(HWCAP_SHA512)); }},
    {"hw.optional.armv8_3_compnum", {0}, [] { return i32(hwcap(HWCAP_FCMA)); }},
    {"hw.optional.arm.FEAT_LSE", {0}, [] { return i32(hwcap(HWCAP_ATOMICS)); }},
    {"hw.optional.arm.FEAT_LSE2", {0}, [] { return i32(hwcap(HWCAP_USCAT)); }},
    {"hw.optional.arm.FEAT_FP16", {0}, [] { return i32(hwcap(HWCAP_FPHP)); }},
    {"hw.optional.arm.FEAT_FHM", {0}, [] { return i32(hwcap(HWCAP_ASIMDFHM)); }},
    {"hw.optional.arm.FEAT_DotProd", {0}, [] { return i32(hwcap(HWCAP_ASIMDDP)); }},
    {"hw.optional.arm.FEAT_FCMA", {0}, [] { return i32(hwcap(HWCAP_FCMA)); }},
    {"hw.optional.arm.FEAT_JSCVT", {0}, [] { return i32(hwcap(HWCAP_JSCVT)); }},
    {"hw.optional.arm.FEAT_LRCPC", {0}, [] { return i32(hwcap(HWCAP_LRCPC)); }},
    {"hw.optional.arm.FEAT_LRCPC2", {0}, [] { return i32(hwcap(HWCAP_ILRCPC)); }},
    {"hw.optional.arm.FEAT_SHA3", {0}, [] { return i32(hwcap(HWCAP_SHA3)); }},
    {"hw.optional.arm.FEAT_SHA512", {0}, [] { return i32(hwcap(HWCAP_SHA512)); }},
    {"hw.optional.arm.FEAT_FlagM", {0}, [] { return i32(hwcap(HWCAP_FLAGM)); }},
    {"hw.optional.arm.FEAT_FlagM2", {0}, [] { return i32(hwcap2(HWCAP2_FLAGM2)); }},
    {"hw.optional.arm.FEAT_FRINTTS", {0}, [] { return i32(hwcap2(HWCAP2_FRINT)); }},
    {"hw.optional.arm.FEAT_I8MM", {0}, [] { return i32(hwcap2(HWCAP2_I8MM)); }},
    {"hw.optional.arm.FEAT_BF16", {0}, [] { return i32(hwcap2(HWCAP2_BF16)); }},
    {"hw.optional.arm.FEAT_DIT", {0}, [] { return i32(hwcap(HWCAP_DIT)); }},
    {"hw.optional.arm.FEAT_DPB", {0}, [] { return i32(hwcap(HWCAP_DCPOP)); }},
    {"hw.optional.arm.FEAT_DPB2", {0}, [] { return i32(hwcap2(HWCAP2_DCPODP)); }},
    {"hw.optional.arm.FEAT_SB", {0}, [] { return i32(hwcap(HWCAP_SB)); }},
    {"hw.optional.arm.FEAT_BTI", {0}, [] { return i32(hwcap2(HWCAP2_BTI)); }},
    {"hw.optional.arm.FEAT_SME", {0}, [] { return i32(0); }},
    {"hw.optional.arm.FEAT_SME2", {0}, [] { return i32(0); }},
    {"hw.optional.arm.FEAT_PAuth", {0}, [] { return i32(hwcap(HWCAP_PACA)); }},
    {"hw.optional.amx_version", {0}, [] { return i32(0); }},
    {"vm.memory_pressure", {0}, [] { return i32(proc::memorystatus_level() < 25 ? 1 : 0); }},
    {"kern.memorystatus_vm_pressure_level", {0}, [] {
      int32_t lvl = proc::memorystatus_level();
      return i32(lvl >= 25 ? 1 : lvl >= 12 ? 2 : 4);
    }},
    {"vm.swapusage", {2, 5}, [] {
      struct SwapUsage { uint64_t total, avail, used; uint32_t page_size, encrypted; };
      static thread_local SwapUsage swap;
      swap = {};
      struct sysinfo si{};
      if (sysinfo(&si) == 0) {
        swap.total = static_cast<uint64_t>(si.totalswap) * si.mem_unit;
        swap.avail = static_cast<uint64_t>(si.freeswap) * si.mem_unit;
        swap.used = swap.total >= swap.avail ? swap.total - swap.avail : 0;
      }
      swap.page_size = 16384;
      return Value{T::kOpaque, nullptr, 0, &swap, sizeof swap};
    }},
    {"vm.page_free_count", {0}, [] { return i32(100000); }},
    {"vm.vm_page_free_target", {0}, [] { return i32(4000); }},
    {"vm.shared_region_pager_reclaimed", {0}, [] { return i32(0); }},
    {"vm.malloc_ranges", {0}, [] { return str("0x400000000:0x500000000 0x780000000:0xfc0000000"); }},
    {"machdep.wake_abstime", {0}, [] { return i64(0); }},
    {"machdep.wake_conttime", {0}, [] { return i64(0); }},
    {"security.mac.amfi.developer_mode_status", {0}, [] { return i32(1); }},
    // The package tree survives disabling Sileo. Only the boot option authorizes its service.
    {"kern.idroid.packages", {0}, [] { return i32(proc::g_sileo_enabled); }},
    {"security.mac.sandbox.sentinel", {0}, [] { return str(".sb-00000000"); }},
};
constexpr int kCount = sizeof kEntries / sizeof kEntries[0];
constexpr int kSyntheticBase = 0x1000;  // OIDs {kSyntheticBase + index}

const Entry* by_name(const char* n, size_t len) {
  for (const auto& e : kEntries)
    if (strlen(e.name) == len && memcmp(e.name, n, len) == 0) return &e;
  return nullptr;
}

const Entry* by_oid(const int* oid, unsigned n) {
  if (n == 1 && oid[0] >= kSyntheticBase && oid[0] < kSyntheticBase + kCount)
    return &kEntries[oid[0] - kSyntheticBase];
  if (n != 2) return nullptr;
  static const struct OidTable {
    const Entry* tbl[10][128]{};
    OidTable() {
      for (const auto& e : kEntries) {
        if (e.oid[0] > 0 && e.oid[0] < 10 && e.oid[1] >= 0 && e.oid[1] < 128 &&
            !tbl[e.oid[0]][e.oid[1]]) {
          tbl[e.oid[0]][e.oid[1]] = &e;
        }
      }
    }
  } kOidTable;
  if (oid[0] > 0 && oid[0] < 10 && oid[1] >= 0 && oid[1] < 128)
    return kOidTable.tbl[oid[0]][oid[1]];
  for (const auto& e : kEntries)
    if (e.oid[0] == oid[0] && e.oid[1] == oid[1]) return &e;
  return nullptr;
}

Sys read_value(const Entry& e, uint64_t oldp, uint64_t oldlenp) {
  Value v = e.get();
  int32_t i32v = static_cast<int32_t>(v.i);
  const void* src;
  size_t len;
  switch (v.type) {
    case T::kStr: src = v.s; len = strlen(v.s) + 1; break;
    case T::kI32: src = &i32v; len = 4; break;
    case T::kI64: src = &v.i; len = 8; break;
    default: src = v.p; len = v.len; break;
  }
  if (!oldlenp) return Sys::ok();
  uint64_t cap;
  memcpy(&cap, reinterpret_cast<void*>(oldlenp), 8);
  // XNU's sysctl_io_number: a 64-bit number read into an int when it fits in one
  // (getpagesize reads hw.pagesize that way).
  if (v.type == T::kI64 && oldp && cap == 4 && v.i == static_cast<int64_t>(i32v)) {
    src = &i32v;
    len = 4;
  }
  if (oldp) {
    // A buffer too short, for a number, a string or a record alike: ENOMEM, and the length
    // comes back 0 (XNU's; tests/abi/clockrate).
    if (cap < len) {
      const uint64_t zero = 0;
      memcpy(reinterpret_cast<void*>(oldlenp), &zero, 8);
      return Sys::fail(d::ENOMEM_);
    }
    memcpy(reinterpret_cast<void*>(oldp), src, len);
  }
  uint64_t l = len;
  memcpy(reinterpret_cast<void*>(oldlenp), &l, 8);
  return Sys::ok();
}

// Values the guest sets for names this table does not know (hw.mempath, ...): kept so
// that a later read returns them.
struct Dyn { char name[96]; uint8_t val[256]; uint32_t len; bool set; };
constexpr int kDynBase = 0x2000;  // OIDs {kDynBase + index} for these
constexpr char kIfCountName[] = "net.link.generic.system.ifcount";
constexpr int kIfCountOid[] = {4, 18, 0, 1, 1};  // Darwin net/if_mib.h
constexpr int kResolve4Oid = 0x1fff;  // net.idroid.resolve4 (bypassing g_dyn)
constexpr int kDnsQueryOid = 0x1ffd;  // net.idroid.dnsquery (bypassing g_dyn)
constexpr int kProcCpuType = 0x1ffe;  // sysctl.proc_cputype, optionally followed by a guest PID
constexpr int kGradeCpuType = 0x1ffc;
constexpr char kGradeCpuTypeName[] = "kern.grade_cputype";
constexpr char kProcCpuTypeName[] = "sysctl.proc_cputype";
constexpr char kResolve4Name[] = "net.idroid.resolve4";
constexpr char kDnsQueryName[] = "net.idroid.dnsquery";

Sys read_proc_cputype(int32_t target, uint64_t oldp, uint64_t oldlenp, uint64_t newp) {
  if (newp) return Sys::fail(d::EPERM_);
  if (target <= 0 || proc::task_of_pid(target) < 0) return Sys::fail(d::ESRCH_);
  if (identity::ios() && proc::cred().euid != 0 && target != proc::self_pid())
    return Sys::fail(d::ESRCH_);
  static const Entry cpu_type = {"sysctl.proc_cputype", {0}, [] { return i32(0x0100000c); }};
  return read_value(cpu_type, oldp, oldlenp);
}
Dyn g_dyn[64];
int g_ndyn;

Dyn* dyn_find(const char* n, size_t len) {
  for (int i = 0; i < g_ndyn; ++i)
    if (strlen(g_dyn[i].name) == len && memcmp(g_dyn[i].name, n, len) == 0) return &g_dyn[i];
  return nullptr;
}

Sys dyn_read(const Dyn& dv, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return Sys::ok();
  uint64_t cap;
  memcpy(&cap, reinterpret_cast<void*>(oldlenp), 8);
  if (oldp) {
    if (cap < dv.len) return Sys::fail(d::ENOMEM_);
    memcpy(reinterpret_cast<void*>(oldp), dv.val, dv.len);
  }
  uint64_t l = dv.len;
  memcpy(reinterpret_cast<void*>(oldlenp), &l, 8);
  return Sys::ok();
}

}  // namespace

// The guest's memory as XNU's copyin/copyout reach it: an address not mapped (writable, for
// a write) is EFAULT for the caller, not a fault in ikernel. A copy-on-write snapshot is
// write-protected until written (memobj::prepare_write).
// Only the guest's range counts: ikernel's own memory is mapped in the same process.
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!vm::range_in_guest(src, n)) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!vm::range_in_guest(dst, n)) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  auto write = [&] { return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n); };
  return write() || (memobj::prepare_write(dst, n) && write());
}

namespace {

// libdyld's Architecture::kernelGrade passes two 32-bit Mach CPU fields
// through newp and reads an int from oldp. A write here never changes state.
Sys grade_cputype(const uint64_t* a) {
  uint32_t cpu[2] = {};
  if (a[4]) {
    if (a[5] < sizeof cpu) return Sys::fail(d::EINVAL_);
    if (!copy_in(cpu, a[4], sizeof cpu)) return Sys::fail(d::EFAULT_);
  }
  int32_t grade = macho::cpu_grade(cpu[0], cpu[1], loader::cpu_subtype());
  ILOG(kTrap, "  kern.grade_cputype type=%#x subtype=%#x grade=%d", cpu[0], cpu[1], grade);
  if (!a[3]) return a[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
  uint64_t cap = 0, len = sizeof grade;
  if (a[2] && !copy_in(&cap, a[3], sizeof cap)) return Sys::fail(d::EFAULT_);
  if (a[2] && cap < len) len = 0;
  if (!copy_out(a[3], &len, sizeof len)) return Sys::fail(d::EFAULT_);
  if (!len) return Sys::fail(d::ENOMEM_);
  if (a[2] && !copy_out(a[2], &grade, len)) return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

// KERN_PROC_PID: struct kinfo_proc (LP64, 648 bytes on arm64).
// Layout: XNU bsd/sys/sysctl.h (kinfo_proc, eproc) and bsd/sys/proc.h (extern_proc),
// as used by the Darwin 27.2 (xnu-13432.42.3) guest. Fill the fields programs read:
// the pid, the name (powerlogd runs only if its parent's is launchd's), the parent, the ids.
// A pid not in the table reads as no process: length 0.
constexpr size_t kKinfoProcSize = 648;

// One process's struct kinfo_proc into b (kKinfoProcSize bytes, zeroed).
void fill_kinfo_proc(int32_t pid, const proc::Info& info, uint8_t* b) {
  auto put = [&](size_t off, uint32_t v) { memcpy(b + off, &v, 4); };
  const int32_t host = proc::host_pid_of(pid);
  put(32, 0x4 | (host > 0 && debugged(host) ? 0x800 : 0));  // p_flag: P_LP64, P_TRACED
  b[36] = info.exited ? 5 : 2;    // p_stat: SZOMB until its parent reaps it, else SRUN
  put(40, static_cast<uint32_t>(pid));
  memcpy(b + 243, info.comm, sizeof info.comm);  // p_comm
  const proc::Cred& cr = info.cred;
  put(392, cr.ruid);  // e_pcred
  put(396, cr.svuid);
  put(400, cr.rgid);
  put(404, cr.svgid);
  put(420, cr.euid);  // e_ucred.cr_uid
  const uint16_t group_count = 1;
  memcpy(b + 424, &group_count, sizeof group_count);  // e_ucred.cr_ngroups
  put(428, cr.egid);  // e_ucred.cr_groups[0]
  put(560, static_cast<uint32_t>(info.ppid));  // e_ppid
  put(564, proc::pgid_of(pid));               // e_pgid
}

Sys kern_proc_pid(int32_t pid, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return oldp ? Sys::fail(d::EFAULT_) : Sys::ok();
  constexpr size_t kSize = kKinfoProcSize;
  proc::Info info;
  uint64_t len = proc::info_of_pid(pid, &info) ? kSize : 0;
  if (oldp && len) {
    uint64_t cap;
    if (!copy_in(&cap, oldlenp, sizeof cap)) return Sys::fail(d::EFAULT_);
    if (cap < kSize) {
      len = 0;
      if (!copy_out(oldlenp, &len, sizeof len)) return Sys::fail(d::EFAULT_);
      return Sys::fail(d::ENOMEM_);
    }
    uint8_t b[kSize] = {};
    fill_kinfo_proc(pid, info, b);
    if (!copy_out(oldp, b, kSize)) return Sys::fail(d::EFAULT_);
  }
  if (!copy_out(oldlenp, &len, sizeof len)) return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

// KERN_PROC_ALL, KERN_PROC_UID and KERN_PROC_RUID: an array of struct kinfo_proc, one a
// process (what ps and a process viewer read). Root gets every process; anyone else its own
// alone, as proc_listpids answers here (an app in its sandbox is refused the list on iOS).
// With no buffer the length is what the list needs now and a few more, as XNU pads it for
// processes started before the second call; a buffer too small is filled and ENOMEM.
Sys kern_proc_list(int what, uint32_t uid, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return oldp ? Sys::fail(d::EFAULT_) : Sys::ok();
  int32_t pids[proc::kMaxProcs];
  int count = 0;
  if (proc::cred().euid == 0) count = proc::guest_pids(pids);
  else pids[count++] = proc::self_pid();
  uint64_t cap = 0;
  if (oldp && !copy_in(&cap, oldlenp, sizeof cap)) return Sys::fail(d::EFAULT_);
  uint64_t len = 0;
  bool full = false;
  for (int i = 0; i < count; ++i) {
    proc::Info info;
    if (!proc::info_of_pid(pids[i], &info)) continue;
    if (what == 5 && info.cred.euid != uid) continue;  // KERN_PROC_UID
    if (what == 6 && info.cred.ruid != uid) continue;  // KERN_PROC_RUID
    if (oldp) {
      if (len + kKinfoProcSize > cap) { full = true; break; }
      uint8_t b[kKinfoProcSize] = {};
      fill_kinfo_proc(pids[i], info, b);
      if (!copy_out(oldp + len, b, kKinfoProcSize)) return Sys::fail(d::EFAULT_);
    }
    len += kKinfoProcSize;
  }
  if (!oldp) len += 8 * kKinfoProcSize;
  if (!copy_out(oldlenp, &len, sizeof len)) return Sys::fail(d::EFAULT_);
  return full ? Sys::fail(d::ENOMEM_) : Sys::ok();
}

// KERN_PROCARGS2: int argc, executable path, NUL, argv[0], NUL, trailing NUL.
// Matches XNU's sysctl_procargsx: read-only, live process only, and caller must
// be root or match the target's effective UID.
Sys kern_procargs2(int32_t pid, uint64_t oldp, uint64_t oldlenp, uint64_t newp) {
  if (newp) return Sys::fail(d::EPERM_);
  if (!oldlenp) return oldp ? Sys::fail(d::EFAULT_) : Sys::ok();
  uint64_t cap = 0;
  if (oldp) {
    if (!copy_in(&cap, oldlenp, sizeof cap)) return Sys::fail(d::EFAULT_);
    constexpr uint64_t kArgMax = 1048576;
    if (cap <= sizeof(int32_t) || cap - sizeof(int32_t) > kArgMax) return Sys::fail(d::EINVAL_);
  }
  proc::Info info;
  if (pid <= 0 || !proc::info_of_pid(pid, &info) || info.exited) return Sys::fail(d::EINVAL_);
  const proc::Cred& caller = proc::cred();
  if (caller.euid != 0 && info.cred.euid != caller.euid) return Sys::fail(d::EINVAL_);
  char data[4 + 512 * 2 + 1] = {};
  if (!proc::path_of(pid, data + 4, 512)) return Sys::fail(d::EINVAL_);
  int32_t argc = 1;
  memcpy(data, &argc, sizeof argc);
  size_t len = strlen(data + 4) + 1;
  memcpy(data + 4 + len, data + 4, len);
  uint64_t size = 4 + 2 * len + 1;
  if (!oldp) return copy_out(oldlenp, &size, sizeof size) ? Sys::ok() : Sys::fail(d::EFAULT_);
  uint64_t out_len = cap < size ? cap : size;
  if (!copy_out(oldp, data, out_len)) return Sys::fail(d::EFAULT_);
  return copy_out(oldlenp, &out_len, sizeof out_len) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

// A write to a known name. kern.willshutdown keeps what launchd writes there as it begins to shut
// down (root's alone, as XNU's), and the crash reports go by it (crashreport.cpp); the other
// names take writes and keep their values.
Sys write_value(const Entry& e, uint64_t newp, uint64_t newlen) {
  if (strcmp(e.name, "kern.willshutdown") != 0) return Sys::ok();
  if (proc::cred().euid != 0) return Sys::fail(d::EPERM_);
  int32_t v = 0;
  if (newlen != sizeof v) return Sys::fail(d::EINVAL_);
  if (!copy_in(&v, newp, sizeof v)) return Sys::fail(d::EFAULT_);
  proc::set_will_shutdown(v);
  return Sys::ok();
}

}  // namespace

// sysctl(int* name, u_int namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen)
Sys sysctl(Ctx&, const uint64_t* a) {
  if (!g_boottime.sec) g_boottime.sec = time(nullptr) - 60;
  const int* name = reinterpret_cast<const int*>(a[0]);
  unsigned n = static_cast<unsigned>(a[1]);
  if (n >= 2 && name[0] == 0 && name[1] == 3) {
    // sysctl.name2oid: newp = name, oldp = int[]
    const char* nm = reinterpret_cast<const char*>(a[4]);
    size_t nl = a[5];
    while (nl && nm[nl - 1] == 0) --nl;
    bool grade = nl == sizeof(kGradeCpuTypeName) - 1 && !memcmp(nm, kGradeCpuTypeName, nl);
    if (grade || (nl == sizeof(kProcCpuTypeName) - 1 && !memcmp(nm, kProcCpuTypeName, nl))) {
      int oid = grade ? kGradeCpuType : kProcCpuType;
      if (!a[3]) return a[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
      uint64_t len = sizeof kProcCpuType, cap = 0;
      if (a[2] && !copy_in(&cap, a[3], 8)) return Sys::fail(d::EFAULT_);
      if (!copy_out(a[3], &len, 8)) return Sys::fail(d::EFAULT_);
      if (!a[2]) return Sys::ok();
      if (cap < len) return Sys::fail(d::ENOMEM_);
      return copy_out(a[2], &oid, len) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    if (nl == sizeof(kIfCountName) - 1 && !memcmp(nm, kIfCountName, nl)) {
      uint64_t cap = 0, size = sizeof kIfCountOid;
      if (a[2] && !copy_in(&cap, a[3], sizeof cap)) return Sys::fail(d::EFAULT_);
      if (!copy_out(a[3], &size, sizeof size)) return Sys::fail(d::EFAULT_);
      if (!a[2]) return Sys::ok();
      if (cap < size) return Sys::fail(d::ENOMEM_);
      return copy_out(a[2], kIfCountOid, size) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    bool dnsquery_name = nl == sizeof(kDnsQueryName) - 1 && !memcmp(nm, kDnsQueryName, nl);
    if (dnsquery_name || (nl == sizeof(kResolve4Name) - 1 && !memcmp(nm, kResolve4Name, nl))) {
      int oid = dnsquery_name ? kDnsQueryOid : kResolve4Oid;
      memcpy(reinterpret_cast<void*>(a[2]), &oid, 4);
      uint64_t l = 4;
      memcpy(reinterpret_cast<void*>(a[3]), &l, 8);
      return Sys::ok();
    }
    const Entry* e = by_name(nm, nl);
    ILOG(kTrap, "  name2oid %.*s", static_cast<int>(nl), nm);
    if (!e && nl < sizeof g_dyn[0].name) {
      // Unknown: an OID that reads ENOENT until the guest writes a value.
      Dyn* dv = dyn_find(nm, nl);
      if (!dv && g_ndyn < 64) {
        dv = &g_dyn[g_ndyn++];
        memcpy(dv->name, nm, nl);
        dv->name[nl] = 0;
      }
      if (dv) {
        int oid = kDynBase + static_cast<int>(dv - g_dyn);
        memcpy(reinterpret_cast<void*>(a[2]), &oid, 4);
        uint64_t l = 4;
        memcpy(reinterpret_cast<void*>(a[3]), &l, 8);
        ILOG(kMissing, "sysctl name2oid %.*s (unknown: settable)", static_cast<int>(nl), nm);
        return Sys::ok();
      }
    }
    if (!e) {
      ILOG(kMissing, "sysctl name2oid %.*s", static_cast<int>(nl), nm);
      return Sys::fail(d::ENOENT_);
    }
    int oid[2];
    unsigned on = e->oid[0] ? 2 : 1;
    if (e->oid[0]) { oid[0] = e->oid[0]; oid[1] = e->oid[1]; }
    else oid[0] = kSyntheticBase + static_cast<int>(e - kEntries);
    memcpy(reinterpret_cast<void*>(a[2]), oid, on * 4);
    uint64_t l = on * 4;
    memcpy(reinterpret_cast<void*>(a[3]), &l, 8);
    return Sys::ok();
  }
  if (n == 1 && name[0] == kResolve4Oid) return resolve4(a);
  if (n == 1 && name[0] == kDnsQueryOid) return dnsquery(a);
  if (n == 1 && name[0] == kGradeCpuType) return grade_cputype(a);
  if ((n == 1 || n == 2) && name[0] == kProcCpuType)
    return read_proc_cputype(n == 2 ? name[1] : proc::self_pid(), a[2], a[3], a[4]);
  if (n == 1 && name[0] >= kDynBase && name[0] < kDynBase + g_ndyn) {
    Dyn& dv = g_dyn[name[0] - kDynBase];
    if (a[4]) {
      dv.len = static_cast<uint32_t>(a[5] < sizeof dv.val ? a[5] : sizeof dv.val);
      memcpy(dv.val, reinterpret_cast<void*>(a[4]), dv.len);
      dv.set = true;
      return Sys::ok();
    }
    if (!dv.set) return Sys::fail(d::ENOENT_);
    return dyn_read(dv, a[2], a[3]);
  }
  const Entry* e = by_oid(name, n);
  if (!e) {
    if (n == 3 && name[0] == 1 && name[1] == 49)  // KERN_PROCARGS2
      return kern_procargs2(name[2], a[2], a[3], a[4]);
    if (n >= 2 && name[0] == 4 && (name[1] == 17 || name[1] == 18))
      return net_mib(name, n, a[2], a[3]);
    if (n == 4 && name[0] == 1 && name[1] == 14 && name[2] == 1)  // KERN_PROC, KERN_PROC_PID
      return kern_proc_pid(name[3], a[2], a[3]);
    if (n >= 3 && name[0] == 1 && name[1] == 14 && (name[2] == 0 || ((name[2] == 5 || name[2] == 6) && n >= 4)))
      return kern_proc_list(name[2], n >= 4 ? static_cast<uint32_t>(name[3]) : 0, a[2], a[3]);
    if (n >= 2 && name[0] == 1 && name[1] == 14) {  // KERN_PROC: the other selections (pgrp, tty, session)
      ILOG(kMissing, "sysctl kern.proc %d", n > 2 ? name[2] : -1);
      if (a[3]) { uint64_t z = 0; memcpy(reinterpret_cast<void*>(a[3]), &z, 8); }
      return Sys::ok();
    }
    ILOG(kMissing, "sysctl oid %d.%d (%u)", n > 0 ? name[0] : -1, n > 1 ? name[1] : -1, n);
    return Sys::fail(d::ENOENT_);
  }
  if (a[4]) return write_value(*e, a[4], a[5]);
  return read_value(*e, a[2], a[3]);
}

// sysctlbyname(const char* name, size_t namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen)
Sys sysctlbyname(Ctx&, const uint64_t* a) {
  if (!g_boottime.sec) g_boottime.sec = time(nullptr) - 60;
  const char* nm = reinterpret_cast<const char*>(a[0]);
  if (a[1] == sizeof(kIfCountName) - 1 && !memcmp(nm, kIfCountName, a[1]))
    return net_mib(kIfCountOid, 5, a[2], a[3]);
  if (a[1] == sizeof(kResolve4Name) - 1 && !memcmp(nm, kResolve4Name, a[1])) return resolve4(a);
  if (a[1] == sizeof(kDnsQueryName) - 1 && !memcmp(nm, kDnsQueryName, a[1])) return dnsquery(a);
  if (a[1] == sizeof(kGradeCpuTypeName) - 1 && !memcmp(nm, kGradeCpuTypeName, a[1]))
    return grade_cputype(a);
  if (a[1] == sizeof(kProcCpuTypeName) - 1 && !memcmp(nm, kProcCpuTypeName, a[1]))
    return read_proc_cputype(proc::self_pid(), a[2], a[3], a[4]);
  const Entry* e = by_name(nm, a[1]);
  if (!e) {
    Dyn* dv = dyn_find(nm, a[1]);
    if (a[4] && a[1] < sizeof g_dyn[0].name) {  // a write: remember it
      if (!dv && g_ndyn < 64) {
        dv = &g_dyn[g_ndyn++];
        memcpy(dv->name, nm, a[1]);
        dv->name[a[1]] = 0;
      }
      if (dv) {
        dv->len = static_cast<uint32_t>(a[5] < sizeof dv->val ? a[5] : sizeof dv->val);
        memcpy(dv->val, reinterpret_cast<void*>(a[4]), dv->len);
        dv->set = true;
      }
      ILOG(kMissing, "sysctlbyname %.*s set (kept)", static_cast<int>(a[1]), nm);
      return Sys::ok();
    }
    if (dv && dv->set) return dyn_read(*dv, a[2], a[3]);
    ILOG(kMissing, "sysctlbyname %.*s", static_cast<int>(a[1]), nm);
    return Sys::fail(d::ENOENT_);
  }
  if (a[4]) return write_value(*e, a[4], a[5]);
  return read_value(*e, a[2], a[3]);
}

}  // namespace idroid::trap
