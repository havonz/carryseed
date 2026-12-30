// SPDX-License-Identifier: GPL-3.0-or-later

#include "gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <linux/vm_sockets.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <map>
#include <mutex>
#include <new>

#include "fileport.h"
#include "gpu_link.h"
#include "iosurface.h"
#include "log.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::gpu {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xE00002F0);

// ---- the two interfaces, as their clients speak them ---------------------------------------------
//
// Apple's IOGPU device client (IOGPUDeviceCreateWithOptions in IOGPU.framework, iOS 27.2.1):
// opened with type 1 | options << 16; selector 2 is the device's info (0x218 bytes out),
// selector 0 its configuration (0x40 bytes out), each with no input and at its exact size,
// or there is no device; selector 4 (0x20 bytes out) may fail.
constexpr uint32_t kIOGPUDeviceClient = 1;
constexpr uint32_t kIOGPUSelConfig = 0, kIOGPUSelDeviceInfo = 2;
constexpr uint32_t kIOGPUConfigSize = 0x40, kIOGPUDeviceInfoSize = 0x218;
constexpr uint32_t kIOGPUConfigSharedMemory = 0x20;  // u64: the shared memory's size

// reims-vgpu's own client (its guest/kext/src/RgfxUserClientABI.hpp, selector map 1, and the
// wire's version 3 in crates/reims-vgpu-graphics/include/reims_graphics_wire.h).
constexpr uint32_t kRgfxClient = 0x52474658;  // 'RGFX'
constexpr uint32_t kRgfxSelectorMap = 1;
constexpr uint32_t kRgfxSelFeatures = 3;
constexpr uint32_t kRgfxSelSharedTextureExport = 23;
constexpr uint32_t kRgfxSelSharedTextureImport = 24;
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kRgfxSelFree = 0x102;
constexpr uint32_t kRgfxSelWaitCompletions = 0x107;
constexpr uint32_t kRgfxSelSurfaceBlock = 0x109;
constexpr uint32_t kRgfxSelDeviceInfo = 0x10b;
constexpr uint32_t kRgfxWireVersion = 3;
constexpr uint64_t kRgfxAllocationsOffset = 4ull << 20;
constexpr uint32_t kRgfxContextObjIdShift = 40;
constexpr uint64_t kRgfxContextVaBase = 1ull << 46;
constexpr uint64_t kRgfxContextVaSpan = 1ull << 41;
// The feature bits the host acts on as it offers them; from bit 3 a bit holds only where
// the guest's driver took it, and this one takes none.
constexpr uint64_t kRgfxFeaturesUnasked = 7;
// Contexts whose bundle takes no span from the kext hold kRgfxContextVaSpan each of the
// guest's GPU addresses, [1 << 46, 1 << 47): 32 of them.
constexpr uint32_t kContexts = 32;

// ---- the recorded device -------------------------------------------------------------------------

struct Record {
  uint32_t magic;  // "IGDV"
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;  // as the host offers them
  uint64_t taken;     // as it read back from a driver that took none
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(Record) == 48);
constexpr uint32_t kRecordMagic = 0x56444749;

// Set before the first fork, and so the same in every process.
bool g_present = false;
// The programs that find no accelerator (--gpu-not), set before the first fork.
constexpr int kMaxKept = 16;
char g_kept[kMaxKept][64];
int g_nkept = 0;
Record g_record;
std::vector<uint8_t> g_info;  // the device info, then the video caps

// IOSurface's own alignment of the bytes per row it works out, and the most a host may ask
// for: a page (reims-vgpu's guest/kext/src/RgfxSurfaceRows.hpp).
constexpr uint32_t kSurfaceRowsLeast = 64;
constexpr uint32_t kSurfaceRowsMost = 4096;
// RgfxDeviceInfo (reims_graphics_wire.h, device info version 3): its `version` word at 0, and its
// `linear_row_alignment` word at 0x454, which the host writes where it offers the surfaces'
// pages to every guest, else 0.
constexpr uint32_t kDeviceInfoVersion = 3;
constexpr size_t kDeviceInfoRowAlignmentAt = 0x454;
// From the device info, at adopt (before the first fork).
uint32_t g_surface_rows = kSurfaceRowsLeast;

// The alignment the device info asks IOSurface for, as the guest kext reads it.
uint32_t row_alignment_of(const std::vector<uint8_t>& info, uint32_t info_size) {
  uint32_t version = 0, host = 0;
  if (info_size < kDeviceInfoRowAlignmentAt + sizeof host || info.size() < info_size) return kSurfaceRowsLeast;
  memcpy(&version, info.data(), sizeof version);
  memcpy(&host, info.data() + kDeviceInfoRowAlignmentAt, sizeof host);
  const bool power = host != 0 && (host & (host - 1)) == 0;
  if (version != kDeviceInfoVersion || !power || host <= kSurfaceRowsLeast || host > kSurfaceRowsMost)
    return kSurfaceRowsLeast;
  return host;
}

// ---- contexts ------------------------------------------------------------------------------------

// Who holds each context, by host pid (0: free), in the arena: a number and a range of
// GPU addresses are one process's among all of them.
struct Table {
  shm::Lock lock;
  int32_t holder[kContexts];
};
Table* g_table = nullptr;

// This process's context: slot + 1 is its number.
std::mutex g_lock;
int g_slot = -1;
uint64_t g_window = 0;
// Bumped at the context's close, which lets its waiters go.
std::atomic<uint32_t> g_closes{0};

void give_back() {
  if (g_slot < 0) return;
  shm::Hold hold(g_table->lock);
  if (g_table->holder[g_slot] == getpid()) g_table->holder[g_slot] = 0;
  g_slot = -1;
}

// Takes the device of a record's bytes. `from` names where they came from, for the log.
bool adopt(const char* from, const std::vector<uint8_t>& bytes) {
  Record r{};
  bool ok = bytes.size() >= sizeof r;
  if (ok) {
    memcpy(&r, bytes.data(), sizeof r);
    ok = r.magic == kRecordMagic && r.device_info_size != 0 && r.device_info_size <= (1u << 20) &&
         r.video_caps_size <= (1u << 20) &&
         bytes.size() == sizeof r + r.device_info_size + r.video_caps_size;
  }
  if (!ok) {
    logf("ikernel: %s: not a device record", from);
    return false;
  }
  if (r.wire_version != kRgfxWireVersion) {
    logf("ikernel: %s: the device speaks wire version %u, this kernel %u", from, r.wire_version,
         kRgfxWireVersion);
    return false;
  }
  if (r.region_size < kRgfxAllocationsOffset || (r.region_size & (r.region_size - 1)) != 0 ||
      r.region_size > (4ull << 30)) {
    logf("ikernel: %s: a region of %llu bytes", from, (unsigned long long)r.region_size);
    return false;
  }
  g_record = r;
  g_info.assign(bytes.begin() + sizeof r, bytes.end());
  g_present = true;
  g_surface_rows = row_alignment_of(g_info, r.device_info_size);
  if (g_surface_rows > kSurfaceRowsLeast)
    logf("ikernel: IOSurface aligns the bytes per row and plane offsets it works out to %u, as the "
         "GPU's host takes linear images in place", g_surface_rows);
  return true;
}

// ---- the host (--gpu SOCKET) ---------------------------------------------------------------------
//
// With a host, this process's client lives there (kernel/gpu_link.h): its calls go as they
// are, each on a connection of its own while it is in flight, and what is done here is the
// client's window. Unix maps individual grants. TCP maps the entire shared huge page.

// The host's socket, "" for none. Set before the first fork.
std::string g_host;
sockaddr_in g_tcp{};
// vsock:CID:PORT, the host of a VMM that joins the guest's vsock to the host (libkrun): the same
// stream and the same huge pages as TCP.
sockaddr_vm g_vsock{};
// A host on a stream (TCP or vsock), whose device lies over the VM's own RAM.
bool tcp() { return g_tcp.sin_family == AF_INET || g_vsock.svm_family == AF_VSOCK; }

bool resolve_vsock() {
  unsigned cid = 0, port = 0;
  int end = 0;
  if (sscanf(g_host.c_str(), "vsock:%u:%u%n", &cid, &port, &end) != 2 ||
      end != static_cast<int>(g_host.size()))
    return false;
  g_vsock.svm_family = AF_VSOCK;
  g_vsock.svm_cid = cid;
  g_vsock.svm_port = port;
  return true;
}
// All clients inherit this file, including across client close and guest exec.
int g_huge_fd = -1;
// TCP: the surface RAM's huge page, and where this process has all of it (0: not yet).
int g_surface_fd = -1;
uint64_t g_surface_window = 0;
// TCP: the pages' guest-physical addresses, and /dev/mem where this kernel lets ikernel map RAM
// by its address. With it each process maps only the region's blocks the host granted it, and
// each surface it uses, as over Unix; without it every process maps both pages whole.
uint64_t g_region_phys = 0, g_surface_phys = 0;
int g_mem_fd = -1;
bool isolated() { return g_mem_fd >= 0; }

// /dev/mem, if a page of the region maps through it (CONFIG_STRICT_DEVMEM off), else -1.
int open_mem(uint64_t phys) {
  const int fd = ::open("/dev/mem", O_RDWR | O_CLOEXEC);
  if (fd < 0) return -1;
  void* probe = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, static_cast<off_t>(phys));
  if (probe == MAP_FAILED) {
    ::close(fd);
    return -1;
  }
  munmap(probe, 4096);
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  ::close(fd);
  return high;
}

bool resolve_tcp() {
  const size_t colon = g_host.rfind(':');
  if (colon <= 4 || colon + 1 == g_host.size()) return false;
  const std::string port = g_host.substr(colon + 1);
  if (port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return false;
  const long number = strtol(port.c_str(), nullptr, 10);
  if (number < 1 || number > 65535) return false;
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(g_host.substr(4, colon - 4).c_str(), port.c_str(), &hints, &res)) return false;
  memcpy(&g_tcp, res->ai_addr, sizeof g_tcp);
  freeaddrinfo(res);
  return true;
}

// A 1 GiB hugetlb file of this VM's, in the private descriptor range (guest descriptors are
// host descriptors), or -1.
int huge_page(const char* name) {
  const int fd = static_cast<int>(syscall(SYS_memfd_create, name, MFD_CLOEXEC | MFD_HUGETLB | MFD_HUGE_1GB));
  if (fd < 0) return -1;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  ::close(fd);
  return high;
}

uint64_t region_phys(int fd) {
  constexpr auto size = gpulink::kRegionBytes;
  if (ftruncate(fd, size)) return 0;
  void* at = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (at == MAP_FAILED) return 0;
  *static_cast<volatile uint8_t*>(at) = 0;  // fault in the single huge page
  const long page = sysconf(_SC_PAGESIZE);
  int map = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  uint64_t entry = 0;
  if (map >= 0) {
    if (page <= 0 || pread(map, &entry, sizeof entry,
                           (reinterpret_cast<uintptr_t>(at) / page) * sizeof entry) != sizeof entry)
      entry = 0;
    ::close(map);
  }
  munmap(at, size);  // the memfd retains the page
  if (!(entry & (1ull << 63))) return 0;
  const uint64_t phys = (entry & ((1ull << 55) - 1)) * page;
  return phys % size == 0 ? phys : 0;
}

// Connections of no client's, for the calls any thread makes (a surface's lock): one a call in
// flight, kept for the next. A fork's child has none of its parent's.
std::mutex g_plain_lock;
std::vector<int> g_plain;
int g_plain_pid = 0;

// The surface RAM's file here: -1 before the first ask, -2 where the host has none.
std::mutex g_ram_lock;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;

// This process's client at the host (g_lock).
uint64_t g_client = 0, g_key = 0;
int g_region_fd = -1;
std::vector<int> g_idle, g_busy;  // its connections
uint32_t g_generation = 0;        // bumped at the client's end: a connection of before is stale
std::map<uint64_t, uint64_t> g_blocks;  // region offset -> bytes, mapped in the window
int g_opens = 0;  // the 'RGFX' connections this process holds

// A vsock connect's wait for the host's answer. Linux waits 2 s by default; a connect that timed
// out (errno 110, in about one boot of three, while apps opened) left that call, and where it
// was the device's opening the whole process, without a GPU: a WebKit GPU process so left a
// web view black (ScriptWidget's editor).
constexpr time_t kVsockConnectSeconds = 15;

// The host link is not a guest socket. Move it before connect (which
// may block), just like the region files. Otherwise a stale guest fd
// can write into the GPU stream, or receive SIGPIPE when its peer exits.
int link_socket(int domain, int type) {
  const int fd = socket(domain, type | SOCK_CLOEXEC, 0);
  if (fd < 0 || fd >= fileport::kPrivate) return fd;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  const int saved = errno;
  ::close(fd);
  errno = saved;
  return high;
}

int dial_once() {
  if (g_vsock.svm_family == AF_VSOCK) {
    int fd = link_socket(AF_VSOCK, SOCK_STREAM);
    if (fd < 0) return -1;
    timeval wait{kVsockConnectSeconds, 0};
    setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_CONNECT_TIMEOUT, &wait, sizeof wait);
    if (connect(fd, reinterpret_cast<sockaddr*>(&g_vsock), sizeof g_vsock)) {
      const int e = errno;
      ::close(fd);
      errno = e;
      return -1;
    }
    return fd;
  }
  if (tcp()) {
    int fd = link_socket(AF_INET, SOCK_STREAM);
    int one = 1;
    if (fd < 0) return -1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) ||
        connect(fd, reinterpret_cast<sockaddr*>(&g_tcp), sizeof g_tcp)) {
      ::close(fd);
      return -1;
    }
    return fd;
  }
  int fd = link_socket(AF_UNIX, SOCK_SEQPACKET);
  if (fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t len = g_host.size();
  memcpy(addr.sun_path, g_host.data(), len);
  if (g_host[0] == '@') addr.sun_path[0] = 0;  // the abstract namespace
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr),
              static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) != 0) {
    const int e = errno;
    ::close(fd);
    errno = e;
    return -1;
  }
  return fd;
}

// A connection to the host. A connect that timed out or was reset while the host is busy is
// tried again, a few times, before the process goes without a GPU; one the host refuses (no
// one listens) is not.
int dial() {
  constexpr int kTries = 4;
  for (int t = 1;; t++) {
    const int fd = dial_once();
    if (fd >= 0 || t == kTries || (errno != ETIMEDOUT && errno != ECONNRESET && errno != EAGAIN && errno != EINTR))
      return fd;
    const int e = errno;
    logf("ikernel: host pid %d: connecting to the GPU's host at %s failed (errno %d), trying again", getpid(),
         g_host.c_str(), e);
    timespec pause{0, 200'000'000L * t};
    nanosleep(&pause, nullptr);
  }
}

// One request and its reply. The reply's bytes past its header land in `bytes`, a file it
// carries in *passed.
bool exchange(int fd, const gpulink::Request& rq, const void* struct_in, gpulink::Reply& rp,
              std::vector<uint8_t>& bytes, int* passed = nullptr) {
  if (tcp()) {
    if (passed) *passed = -1;
    if (rq.struct_in_size > gpulink::kStructMax ||
        !gpulink::write_all(fd, &rq, sizeof rq) ||
        !gpulink::write_all(fd, struct_in, rq.struct_in_size) ||
        !gpulink::read_exact(fd, &rp, sizeof rp) ||
        rp.struct_out_size > gpulink::kStructMax || rp.scalars_out > gpulink::kScalars)
      return false;
    bytes.resize(rp.struct_out_size);
    return gpulink::read_exact(fd, bytes.data(), bytes.size());
  }
  iovec out[2] = {{const_cast<gpulink::Request*>(&rq), gpulink::kUnixHeader},
                  {const_cast<void*>(struct_in), rq.struct_in_size}};
  msghdr msg{};
  msg.msg_iov = out;
  msg.msg_iovlen = rq.struct_in_size ? 2 : 1;
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  if (n != static_cast<ssize_t>(gpulink::kUnixHeader + rq.struct_in_size)) return false;
  const bool small_reply = rq.op != gpulink::kHello && rq.struct_out_max <= 256;
  alignas(gpulink::Reply) uint8_t small_buf[sizeof rp + 256];
  std::vector<uint8_t> large_buf;
  uint8_t* recv_buf = small_buf;
  size_t recv_cap = sizeof small_buf;
  if (!small_reply) {
    large_buf.resize(sizeof rp + gpulink::kStructMax);
    recv_buf = large_buf.data();
    recv_cap = large_buf.size();
  }
  iovec in = {recv_buf, recv_cap};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  msghdr reply{};
  reply.msg_iov = &in;
  reply.msg_iovlen = 1;
  reply.msg_control = control;
  reply.msg_controllen = sizeof control;
  do n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC);
  while (n < 0 && errno == EINTR);
  int got = -1;
  for (cmsghdr* cm = CMSG_FIRSTHDR(&reply); cm; cm = CMSG_NXTHDR(&reply, cm))
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) memcpy(&got, CMSG_DATA(cm), sizeof got);
  bool ok = n >= static_cast<ssize_t>(sizeof rp) && (reply.msg_flags & MSG_TRUNC) == 0;
  if (ok) {
    memcpy(&rp, recv_buf, sizeof rp);
    ok = sizeof rp + rp.struct_out_size == static_cast<size_t>(n) && rp.scalars_out <= gpulink::kScalars;
  }
  if (ok) {
    if (rp.struct_out_size) bytes.assign(recv_buf + sizeof rp, recv_buf + n);
    else bytes.clear();
  }
  if (ok && passed) *passed = got;
  else if (got >= 0) ::close(got);
  return ok;
}

// A connection of this process's client for one call, the client opened at the first.
int take_connection(uint32_t* generation) {
  std::lock_guard<std::mutex> hold(g_lock);
  *generation = g_generation;
  if (!g_idle.empty()) {
    int fd = g_idle.back();
    g_idle.pop_back();
    g_busy.push_back(fd);
    return fd;
  }
  int fd = dial();
  if (fd < 0) {
    logf("ikernel: host pid %d: the GPU's host at %s is gone (errno %d)", getpid(), g_host.c_str(), errno);
    return -1;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = g_client ? gpulink::kAttach : gpulink::kOpen;
  rq.client = g_client;
  rq.key = g_key;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  int region = -1;
  if (!exchange(fd, rq, nullptr, rp, bytes, &region) || rp.result != 0 || (!g_client && !tcp() && region < 0)) {
    if (region >= 0) ::close(region);
    ::close(fd);
    return -1;
  }
  if (!g_client) {
    g_client = rp.client;
    g_key = rp.key;
    g_region_fd = region;
  } else if (region >= 0) {
    ::close(region);
  }
  g_busy.push_back(fd);
  return fd;
}

void give_connection(int fd, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_busy.begin(), g_busy.end(), fd);
  if (it != g_busy.end()) g_busy.erase(it);
  // Retire just this channel on failure. Other connections keep the host client alive.
  if (good && generation == g_generation) g_idle.push_back(fd);
  else ::close(fd);
}

// The client's end here (g_lock held): its connections closed, which is its close at the
// host, the calls in flight on them let go. The window's range is the caller's to drop.
void end_client() {
  for (int fd : g_idle) ::close(fd);
  g_idle.clear();
  // A call in flight holds its connection, and closes it as it returns.
  for (int fd : g_busy) shutdown(fd, SHUT_RDWR);
  if (g_region_fd >= 0) ::close(g_region_fd);
  g_region_fd = -1;
  g_client = g_key = 0;
  g_blocks.clear();
  g_generation++;
}

// The shared events' ports no process holds any more, which the host has yet to hear of
// (in the arena: the process that let go of the last right may be one that is ending).
struct GonePorts {
  shm::Lock lock;
  uint32_t count;
  uint64_t names[512];
};
GonePorts* g_gone = nullptr;

// A request of no client's, on `fd`: the reply's result, kIOReturnNotReady where the host is
// gone.
int32_t plain_call(int fd, gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  for (uint64_t v : in) rq.in[rq.scalars_in++] = v;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(fd, rq, nullptr, rp, bytes)) return kIOReturnNotReady;
  if (out0) *out0 = rp.out[0];
  return rp.result;
}

// Tells the host of the ports that went since the last call.
void tell_gone_ports() {
  if (!g_gone || !g_gone->count) return;
  std::vector<uint64_t> names;
  {
    shm::Hold hold(g_gone->lock);
    names.assign(g_gone->names, g_gone->names + g_gone->count);
    g_gone->count = 0;
  }
  if (names.empty()) return;
  int fd = dial();
  if (fd < 0) return;
  for (uint64_t name : names) plain_call(fd, gpulink::kEventUnname, {name});
  ::close(fd);
}

int32_t host_method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
                    uint64_t struct_out_max, std::vector<uint64_t>& out,
                    std::vector<uint8_t>& struct_out, gpulink::Op op = gpulink::kMethod) {
  if (in.size() > gpulink::kScalars || out.size() > gpulink::kScalars ||
      struct_in.size() > gpulink::kStructMax)
    return kIOReturnBadArgument;
  if (op == gpulink::kMethod && selector == kRgfxSelSharedTextureExport && in.size() == 3) {
    // Capability check: the exporting process must hold the token IOSurface, and the host must
    // be told via kSurfaceGone once every process and mach port lets go of it.
    if (in[2] > UINT32_MAX) return kIOReturnBadArgument;
    if (!iosurface::mark_shared_texture(static_cast<uint32_t>(in[2]))) return kIOReturnNotFound;
  }
  if (op == gpulink::kMethod && selector == kRgfxSelSharedTextureImport && in.size() == 4) {
    // Capability check: only a process that holds the token IOSurface may open its texture.
    if (in[3] > UINT32_MAX) return kIOReturnBadArgument;
    if (!iosurface::held(static_cast<uint32_t>(in[3]))) return kIOReturnNotFound;
  }
  if (selector == kRgfxSelSurfaceBlock && in.size() == 6 && op == gpulink::kMethod) {
    // A surface's block in place (base, length, size, 1, IOSurfaceID, cacheable): the host
    // hears where the surface's pixels lie in the surface RAM. One that lies in none is copied.
    uint64_t at = 0, length = 0;
    if (!iosurface::pages_for_gpu(static_cast<uint32_t>(in[4]), in[0], in[1], &at, &length))
      return kIOReturnUnsupported;
    std::vector<uint64_t> more(in);
    more.push_back(at);
    more.push_back(length);
    return host_method(selector, more, struct_in, struct_out_max, out, struct_out, op);
  }
  if ((!tcp() || isolated()) && selector == kRgfxSelFree && in.size() == 1) {
    // The block leaves the process before the host learns of its release.
    std::lock_guard<std::mutex> hold(g_lock);
    auto it = g_blocks.find(in[0]);
    if (it != g_blocks.end()) {
      if (g_window)
        mmap(reinterpret_cast<void*>(g_window + it->first), it->second, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      g_blocks.erase(it);
    }
  }
  uint32_t generation = 0;
  int fd = take_connection(&generation);
  if (fd < 0) return kIOReturnNotReady;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  rq.selector = selector;
  rq.scalars_in = static_cast<uint32_t>(in.size());
  rq.scalars_out = static_cast<uint32_t>(out.size());
  rq.struct_in_size = static_cast<uint32_t>(struct_in.size());
  rq.struct_out_max = struct_out_max;
  for (size_t i = 0; i < in.size(); ++i) rq.in[i] = in[i];
  gpulink::Reply rp{};
  const bool answered = exchange(fd, rq, struct_in.data(), rp, struct_out);
  give_connection(fd, generation, answered);
  if (!answered) {
    // The client ended under the call (its close here, or the host's end).
    struct_out.clear();
    return selector == kRgfxSelWaitCompletions ? kIOReturnNotOpen : kIOReturnAborted;
  }
  for (size_t i = 0; i < out.size(); ++i) out[i] = rp.out[i];
  if (struct_out.size() > struct_out_max) struct_out.resize(struct_out_max);
  if (rp.result != 0) return rp.result;
  if (selector != kRgfxSelOpenContext && rp.map_size == 0) return 0;
  std::lock_guard<std::mutex> hold(g_lock);
  if (generation != g_generation) return kIOReturnNotOpen;
  if (selector == kRgfxSelOpenContext) {
    // A hugetlb page cannot be split into individual grants, but /dev/mem maps it by address.
    if (!g_window && tcp() && !isolated()) {
      const auto size = gpulink::kRegionBytes;
      g_window = vm::allocate(size, vm::kAllocHint, size);
      if (g_window && mmap(reinterpret_cast<void*>(g_window), size, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_FIXED, g_huge_fd, 0) == MAP_FAILED) {
        logf("ikernel: no mapping of the GPU region at %#llx (fd %d, errno %d)",
             (unsigned long long)g_window, g_huge_fd, errno);
        vm::release(g_window, size);
        g_window = 0;
      }
    } else if (!g_window) {
      g_window = vm::allocate(g_record.region_size);
    }
    if (!g_window) return kIOReturnNoMemory;
    if (out.size() > 4) {
      out[3] = g_window;
      out[4] = g_record.region_size;
    }
  }
  if ((!tcp() || isolated()) && rp.map_size != 0) {
    const int file = isolated() ? g_mem_fd : g_region_fd;
    const uint64_t base = isolated() ? g_region_phys : 0;
    if (!g_window || rp.map_offset > g_record.region_size ||
        rp.map_size > g_record.region_size - rp.map_offset ||
        mmap(reinterpret_cast<void*>(g_window + rp.map_offset), rp.map_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, file, static_cast<off_t>(base + rp.map_offset)) == MAP_FAILED) {
      logf("ikernel: no mapping of the GPU region's block at %#llx (%llu bytes, errno %d)",
           (unsigned long long)rp.map_offset, (unsigned long long)rp.map_size, errno);
      return kIOReturnNoMemory;
    }
    g_blocks[rp.map_offset] = rp.map_size;
  }
  return 0;
}

}  // namespace

bool use_record(const char* host_path) {
  int fd = ::open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: --gpu-record %s: errno %d", host_path, errno);
    return false;
  }
  std::vector<uint8_t> bytes((2u << 20) + sizeof(Record) + 1);
  ssize_t n = read(fd, bytes.data(), bytes.size());
  ::close(fd);
  bytes.resize(n > 0 ? static_cast<size_t>(n) : 0);
  if (!adopt(host_path, bytes)) return false;
  g_table = shm::make<Table>();
  return true;
}

bool use_host(const char* socket_path) {
  g_host = socket_path;
  const bool valid = g_host.starts_with("tcp:")     ? resolve_tcp() :
                     g_host.starts_with("vsock:") ? resolve_vsock() :
                     !g_host.empty() && g_host.size() < sizeof(sockaddr_un{}.sun_path);
  if (!valid) {
    logf("ikernel: --gpu %s: not a socket's name", socket_path);
    g_host.clear();
    return false;
  }
  int fd = dial();
  if (fd < 0) {
    logf("ikernel: --gpu %s: no host there (errno %d)", socket_path, errno);
    g_host.clear();
    return false;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kHello;
  if (tcp()) {
    g_huge_fd = huge_page("idroid-gpu-region");
    if (g_huge_fd >= 0) rq.region_phys = region_phys(g_huge_fd);
    if (!rq.region_phys)
      logf("ikernel: cannot obtain 1 GiB GPU huge page address (check hugetlb and pagemap access)");
    // A second page for the surfaces, drawn in place there; without one they are copied.
    g_surface_fd = huge_page("idroid-gpu-surfaces");
    if (g_surface_fd >= 0) rq.surface_phys = region_phys(g_surface_fd);
    if (!rq.surface_phys && g_surface_fd >= 0) {
      ::close(g_surface_fd);
      g_surface_fd = -1;
    }
  }
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool ok = (!tcp() || rq.region_phys) && exchange(fd, rq, nullptr, rp, bytes) &&
                  rp.result == 0 && adopt(socket_path, bytes) &&
                  (!tcp() || g_record.region_size == gpulink::kRegionBytes);
  ::close(fd);
  if (!ok) {
    if (g_huge_fd >= 0) ::close(g_huge_fd);
    g_huge_fd = -1;
    if (g_surface_fd >= 0) ::close(g_surface_fd);
    g_surface_fd = -1;
    g_present = false;
    logf("ikernel: --gpu %s: the host gave no device", socket_path);
    g_host.clear();
  }
  if (ok && tcp()) {
    g_region_phys = rq.region_phys;
    g_surface_phys = rq.surface_phys;
    g_mem_fd = open_mem(g_region_phys);
    logf("ikernel: GPU region %s", isolated() ? "granted block by block (/dev/mem)"
                                               : "mapped whole in every process (no /dev/mem)");
  }
  if (ok) g_gone = shm::make<GonePorts>();
  return ok;
}

bool present() { return g_present; }

uint32_t surface_row_alignment() { return g_surface_rows; }

void keep_from(const char* program) {
  if (g_nkept < kMaxKept) snprintf(g_kept[g_nkept++], sizeof g_kept[0], "%s", program);
}

bool kept_from(const char* program) {
  for (int i = 0; i < g_nkept; ++i)
    if (strcmp(g_kept[i], program) == 0) return true;
  return false;
}

bool kept_from_here() {
  const char* base = strrchr(g_exe_path, '/');
  return kept_from(base ? base + 1 : g_exe_path);
}

int32_t open(uint32_t type) {
  if (!g_present) return kIOReturnUnsupported;
  if (type == kRgfxClient) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_opens++;
    return 0;
  }
  if ((type & 0xffff) == kIOGPUDeviceClient || (type & 0xffff) == 5) return 0;
  return kIOReturnUnsupported;
}

void close(uint32_t type) {
  if (type != kRgfxClient) return;
  std::lock_guard<std::mutex> hold(g_lock);
  if (g_opens > 0) g_opens--;
  if (!g_host.empty()) {
    // The process's connections share its one client at the host, which the last ends.
    if (g_opens > 0) return;
    end_client();
    if (g_window) vm::release(g_window, g_record.region_size);
    g_window = 0;
    return;
  }
  if (g_slot < 0) return;
  give_back();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_closes.fetch_add(1);
  shm::wake_all(&g_closes);
}

void reset() {
  std::lock_guard<std::mutex> hold(g_lock);
  g_opens = 0;
  g_window = 0;  // vm::reset dropped it
  g_surface_window = 0;
  if (!g_host.empty()) {
    end_client();
    return;
  }
  give_back();
}

void reset_after_fork() {
  // The parent's client is the parent's: its connections are only closed here, which ends
  // nothing while the parent holds them, and its window's range is free again.
  new (&g_lock) std::mutex();
  new (&g_plain_lock) std::mutex();
  new (&g_ram_lock) std::mutex();
  if (g_host.empty()) {
    g_slot = -1;  // the parent's, by its pid in the table
  } else {
    for (int fd : g_idle) ::close(fd);
    for (int fd : g_busy) ::close(fd);
    g_idle.clear();
    g_busy.clear();
    if (g_region_fd >= 0) ::close(g_region_fd);
    g_region_fd = -1;
    g_client = g_key = 0;
    g_blocks.clear();
  }
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_opens = 0;
}

int32_t method(uint32_t type, uint32_t selector, const std::vector<uint64_t>& in,
               const std::string& struct_in, uint64_t struct_out_max, std::vector<uint64_t>& out,
               std::vector<uint8_t>& struct_out) {
  struct_out.clear();
  if (!g_present) return kIOReturnUnsupported;

  if (type != kRgfxClient) {
    // The IOGPU base's device client.
    if (!in.empty() || !out.empty() || !struct_in.empty()) return kIOReturnUnsupported;
    if (selector == kIOGPUSelDeviceInfo && struct_out_max == kIOGPUDeviceInfoSize) {
      // All zero: its u32 at 0x14 counts a table the base reads, and this device has none.
      struct_out.assign(kIOGPUDeviceInfoSize, 0);
      return 0;
    }
    if (selector == kIOGPUSelConfig && struct_out_max == kIOGPUConfigSize) {
      // No memory of the GPU's own (0x10); the shared memory is the region's.
      struct_out.assign(kIOGPUConfigSize, 0);
      memcpy(struct_out.data() + kIOGPUConfigSharedMemory, &g_record.region_size, 8);
      return 0;
    }
    return kIOReturnUnsupported;
  }

  if (!g_host.empty()) {
    {
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_opens == 0) return kIOReturnNotOpen;
    }
    if (!log_on(Log::kFrames)) return host_method(selector, in, struct_in, struct_out_max, out, struct_out);
    // --log frames: once a second while this process calls, how many calls of the bundle's
    // went to the host and how long they took from here (the wait for completions apart: it
    // is a thread's sleep), with the object creates and destroys (selector 0x105) named.
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int32_t r = host_method(selector, in, struct_in, struct_out_max, out, struct_out);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const uint64_t us = static_cast<uint64_t>((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000);
    static std::mutex note_lock;
    static uint64_t since_us = 0, calls = 0, calls_us = 0, submits = 0, submits_us = 0, longest_us = 0;
    std::lock_guard<std::mutex> hold(note_lock);
    const uint64_t now_us = static_cast<uint64_t>(t1.tv_sec) * 1000000ull + static_cast<uint64_t>(t1.tv_nsec) / 1000;
    if (selector != 0x107) {
      if (!since_us) since_us = now_us;
      ++calls, calls_us += us;
      if (selector == 0x105) ++submits, submits_us += us;
      if (us > longest_us) longest_us = us;
      if (now_us - since_us >= 1000000) {
        logf("gpu calls: %llu in %llu ms took %.1f ms (longest %.1f); of them %llu creates and destroys, %.1f ms",
             (unsigned long long)calls, (unsigned long long)((now_us - since_us) / 1000), calls_us / 1e3,
             longest_us / 1e3, (unsigned long long)submits, submits_us / 1e3);
        since_us = now_us, calls = calls_us = submits = submits_us = longest_us = 0;
      }
    }
    return r;
  }

  switch (selector) {
    case kRgfxSelFeatures:
      // The device's feature word, the kext's own (none of its optional calls are here),
      // and the selector map these numbers are of.
      if (!in.empty() || out.size() != 3) return kIOReturnBadArgument;
      out[0] = (g_record.features & kRgfxFeaturesUnasked) | (g_record.taken & ~kRgfxFeaturesUnasked);
      out[1] = 0;
      out[2] = kRgfxSelectorMap;
      return 0;
    case kRgfxSelDeviceInfo:
      // The device info alone, or with the video caps after it, at its exact size.
      if (!in.empty() || !struct_in.empty()) return kIOReturnBadArgument;
      if (struct_out_max != g_record.device_info_size && struct_out_max != g_info.size())
        return kIOReturnBadArgument;
      struct_out.assign(g_info.begin(), g_info.begin() + static_cast<ptrdiff_t>(struct_out_max));
      return 0;
    case kRgfxSelOpenContext: {
      // The context's number, its object-id and GPU-address bases, and its window: the
      // range of this process where its parts of the region lie, nothing of it mapped yet.
      // Five outputs: a client that asks for the span or a doorbell page reads a kext
      // feature this one does not offer.
      if (!in.empty() || out.size() != 5) return kIOReturnBadArgument;
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_slot >= 0) return kIOReturnExclusiveAccess;
      int slot = -1;
      {
        shm::Hold table(g_table->lock);
        for (uint32_t i = 0; i < kContexts && slot < 0; ++i) {
          int32_t pid = g_table->holder[i];
          // A holder that is gone (killed, or ended without a close) left its slot.
          if (pid == 0 || (kill(pid, 0) != 0 && errno == ESRCH)) slot = static_cast<int>(i);
        }
        if (slot >= 0) g_table->holder[slot] = getpid();
      }
      if (slot < 0) return kIOReturnNoResources;
      g_slot = slot;
      g_window = vm::allocate(g_record.region_size);
      if (!g_window) {
        give_back();
        return kIOReturnNoMemory;
      }
      const uint64_t number = static_cast<uint64_t>(slot) + 1;
      out[0] = number;
      out[1] = number << kRgfxContextObjIdShift;
      out[2] = kRgfxContextVaBase + static_cast<uint64_t>(slot) * kRgfxContextVaSpan;
      out[3] = g_window;
      out[4] = g_record.region_size;
      return 0;
    }
    case kRgfxSelWaitCompletions: {
      // Returns when the count of completions is no longer the one given. With no host
      // nothing completes, so only the context's close ends the wait.
      if (in.empty() || out.size() != 1) return kIOReturnBadArgument;
      uint32_t closes;
      {
        std::lock_guard<std::mutex> hold(g_lock);
        if (g_slot < 0) return kIOReturnNotOpen;
        closes = g_closes.load();
      }
      while (g_closes.load() == closes && !exec_stop_requested()) shm::wait(&g_closes, closes, -1);
      return kIOReturnNotOpen;
    }
    default:
      return kIOReturnUnsupported;
  }
}

// ---- shared events' ports ------------------------------------------------------------------------

uint64_t event_port_open() {
  if (g_host.empty()) return 0;
  tell_gone_ports();
  int fd = dial();
  if (fd < 0) return 0;
  uint64_t name = 0;
  if (plain_call(fd, gpulink::kEventPort, {}, &name) != 0) name = 0;
  ::close(fd);
  return name;
}

int32_t event_method(uint64_t name, uint32_t selector, const std::vector<uint64_t>& in,
                     std::vector<uint64_t>& out) {
  // reims-vgpu's kRgfxSharedEventMethodExport and kRgfxSharedEventMethodImport: the context,
  // the event's id and its listen queue's in; the device's status out, and the value for an
  // import.
  constexpr uint32_t kExport = 10, kImport = 11;
  if (g_host.empty()) return kIOReturnUnsupported;
  const bool exporting = selector == kExport;
  if ((!exporting && selector != kImport) || in.size() != 3 || out.size() != (exporting ? 1u : 2u))
    return kIOReturnUnsupported;
  {
    // The caller's context is its client's, which it has open.
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnBadArgument;
  }
  tell_gone_ports();
  std::vector<uint8_t> none;
  return host_method(0, {name, in[0], in[1], in[2]}, std::string(), 0, out, none,
                     exporting ? gpulink::kEventExport : gpulink::kEventImport);
}

void event_port_gone(uint64_t name) {
  if (!g_gone) return;
  shm::Hold hold(g_gone->lock);
  if (g_gone->count < sizeof g_gone->names / sizeof g_gone->names[0]) g_gone->names[g_gone->count++] = name;
}

namespace {
// The display's connection to the host: the thread that shows swaps is its only user.
int g_display_fd = -1;
int g_display_pid = 0;

int32_t display_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  if (g_display_pid != getpid()) {  // a fork's child: the parent's connection is not its own
    if (g_display_fd >= 0) ::close(g_display_fd);
    g_display_fd = -1;
    g_display_pid = getpid();
  }
  if (g_display_fd < 0) g_display_fd = dial();
  if (g_display_fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(g_display_fd, op, in, out0);
  if (r == kIOReturnNotReady) {  // no answer, or the port names no event
    ::close(g_display_fd);
    g_display_fd = -1;
  }
  return r;
}
}  // namespace

bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms) {
  return display_call(gpulink::kEventWait, {name, value, timeout_ms}) == 0;
}

void event_signal(uint64_t name, uint64_t value) { display_call(gpulink::kEventSignal, {name, value}); }

int event_watch_open() { return g_host.empty() ? -1 : dial(); }

int32_t event_watch_wait(int fd, uint64_t name, uint64_t value, uint32_t timeout_ms, uint64_t* now_out) {
  if (fd < 0) return kIOReturnNotReady;
  return plain_call(fd, gpulink::kEventWait, {name, value, timeout_ms}, now_out);
}

bool present_surface(uint32_t surface, bool* copied, uint64_t since_ns, uint64_t period_ns, uint64_t panel) {
  uint64_t out = 0;
  const bool shown = display_call(gpulink::kPresent, {surface, since_ns, period_ns, panel}, &out) == 0;
  if (copied) *copied = shown && out == 1;
  return shown;
}

namespace {
int32_t any_call(gpulink::Op op, std::initializer_list<uint64_t> in) {
  if (g_host.empty()) return kIOReturnUnsupported;
  int fd = -1;
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (g_plain_pid != getpid()) {
      for (int old : g_plain) ::close(old);
      g_plain.clear();
      g_plain_pid = getpid();
    }
    if (!g_plain.empty()) {
      fd = g_plain.back();
      g_plain.pop_back();
    }
  }
  if (fd < 0) fd = dial();
  if (fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(fd, op, in);
  if (r == kIOReturnNotReady) {
    ::close(fd);
    return r;
  }
  std::lock_guard<std::mutex> hold(g_plain_lock);
  if (g_plain_pid == getpid() && g_plain.size() < 4) g_plain.push_back(fd);
  else ::close(fd);
  return r;
}

}  // namespace

bool surface_ram(int* fd, uint64_t* size) {
  if (g_host.empty()) return false;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  if (g_ram_fd == -1) {
    g_ram_fd = -2;
    const int link = dial();
    if (link >= 0) {
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kSurfaceRam;
      gpulink::Reply rp{};
      std::vector<uint8_t> bytes;
      int file = -1;
      if (tcp() && exchange(link, rq, nullptr, rp, bytes) && rp.result == 0 && g_surface_fd >= 0 &&
          rp.out[0] == gpulink::kRegionBytes) {
        g_ram_fd = isolated() ? g_mem_fd : g_surface_fd;
        g_ram_size = rp.out[0];
      } else if (!tcp() && exchange(link, rq, nullptr, rp, bytes, &file) && rp.result == 0 && file >= 0 &&
                 rp.out[0] != 0) {
        g_ram_fd = file;
        g_ram_size = rp.out[0];
      } else if (file >= 0) {
        ::close(file);
      }
      ::close(link);
    }
  }
  if (g_ram_fd < 0) return false;
  *fd = g_ram_fd;
  *size = g_ram_size;
  return true;
}

uint64_t surface_ram_offset() { return isolated() ? g_surface_phys : 0; }

uint64_t surface_window() {
  if (!tcp() || g_surface_fd < 0 || isolated()) return 0;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  if (!g_surface_window) {
    // A huge page is mapped whole, at an address of its alignment, once a process.
    const auto size = gpulink::kRegionBytes;
    const uint64_t at = vm::allocate(size, vm::kAllocHint, size);
    if (at && mmap(reinterpret_cast<void*>(at), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                   g_surface_fd, 0) != MAP_FAILED) {
      g_surface_window = at;
    } else {
      logf("ikernel: no mapping of the GPU surface RAM (errno %d)", errno);
      if (at) vm::release(at, size);
    }
  }
  return g_surface_window;
}

void surface_lock(uint32_t id, bool read_only) { any_call(gpulink::kSurfaceLock, {id, read_only ? 1u : 0u}); }

void event_signal_any(uint64_t name, uint64_t value) { any_call(gpulink::kEventSignal, {name, value}); }

bool surface_gone(uint32_t id) { return any_call(gpulink::kSurfaceGone, {id}) == 0; }

// ---- VideoToolbox's paravirtual messages (kernel/vt.cpp) ---------------------------------------

bool vt_offered() {
  static std::atomic<int> state{-1};
  int known = state.load();
  if (known >= 0) return known != 0;
  uint64_t taken = 0;
  if (g_present) {
    const int fd = dial();
    if (fd >= 0) {
      if (plain_call(fd, gpulink::kVtState, {}, &taken) != 0) taken = 0;
      ::close(fd);
    }
  }
  state.store(taken ? 1 : 0);
  return taken != 0;
}

int32_t vt_send(const gpulink::VtSend& m, int32_t* status, uint64_t* serial) {
  const int fd = dial();
  if (fd < 0) return kIOReturnNotReady;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kVtSend;
  rq.struct_in_size = sizeof m;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool answered = exchange(fd, rq, &m, rp, bytes);
  ::close(fd);
  if (!answered) return kIOReturnNotReady;
  *status = static_cast<int32_t>(rp.out[0]);
  *serial = rp.out[1];
  return rp.result;
}

int vt_listen(uint64_t* serial) {
  const int fd = dial();
  if (fd < 0) return -1;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kVtListen;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(fd, rq, nullptr, rp, bytes) || rp.result != 0) {
    ::close(fd);
    return -1;
  }
  *serial = rp.out[0];
  return fd;
}

}  // namespace idroid::gpu
