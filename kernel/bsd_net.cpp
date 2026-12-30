// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "commpage.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "identity.h"
#include "kevent.h"
#include "log.h"
#include "proc.h"
#include "torch.h"
#include "memobj.h"
#include "nosigpipe.h"
#include "path.h"
#include "shm.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"
#include "wifi.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
bool net_lo_reconnect(int fd);
bool net_ctl_fd(int fd);
Sys net_ctl_write(int fd, const void* buf, size_t len);
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = 4;
constexpr int kIpOutIf = 0x25e0;

// A connected datagram socket addressed to itself carries PF_ROUTE acknowledgements.
// Linux allocates its unique local address (autobind). Its queue and address therefore
// follow the socket through dup and fork without another descriptor to close or inherit.
std::atomic<bool> g_has_routes{false};

Sys open_route_socket(int type) {
  if (type != SOCK_RAW) return Sys::fail(d::err(EPROTOTYPE));
  int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (fd < 0) return host(fd);
  sockaddr_un name{};
  name.sun_family = AF_UNIX;
  sockaddr* addr = reinterpret_cast<sockaddr*>(&name);
  socklen_t len = sizeof name;
  if (bind(fd, addr, offsetof(sockaddr_un, sun_path)) || getsockname(fd, addr, &len) || connect(fd, addr, len)) {
    int e = errno;
    close(fd);
    return Sys::fail(d::err(e));
  }
  g_has_routes = true;
  return Sys::ok(fd);
}

// Tracks PF_SYSTEM control socketpairs: inert controls use non-blocking sends so their
// unread peer buffer never stalls, while com.apple.network.statistics (id 2) answers
// Darwin ntstat queries on the peer end.
constexpr int kInertBits = 1024;
constexpr uint32_t kNstatCtlId = 2;
std::atomic<uint64_t> g_inert_ctl[kInertBits / 64];

struct NstatWatch {
  uint32_t provider = 0;
  uint64_t filter = 0;
  int32_t target_pid = 0;
};

struct CtlSocket {
  int fd = -1;
  int peer = -1;
  uint32_t ctl_id = 0;
  std::vector<NstatWatch> watches;
  std::vector<uint64_t> announced;
  std::vector<uint64_t> removed;
};

std::mutex g_ctl_lock;
std::vector<CtlSocket> g_ctl_sockets;
std::atomic<bool> g_has_nstat{false};

// Linux reports HUP for both a peer shutdown and a close. Keep weak
// references only to guest stream pairs, under the socket table's fork
// lock. A cookie prevents a recycled descriptor from naming a new peer.
struct PairEnd { uint64_t cookie, peer; };
std::unordered_map<int, PairEnd> g_pair_ends;

uint64_t socket_cookie(int fd) {
  uint64_t cookie = 0;
  socklen_t size = sizeof cookie;
  return getsockopt(fd, SOL_SOCKET, SO_COOKIE, &cookie, &size) ? 0 : cookie;
}

void set_inert_ctl(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_inert_ctl[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_inert_ctl[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

bool is_inert_ctl(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_inert_ctl[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

void ctl_register(int fd, int peer) {
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (auto& s : g_ctl_sockets) {
    if (s.fd == fd) {
      if (s.peer >= 0 && s.peer != peer) close(s.peer);
      s = CtlSocket{fd, peer, 0, {}, {}, {}};
      return;
    }
  }
  g_ctl_sockets.push_back(CtlSocket{fd, peer, 0, {}, {}, {}});
}

void ctl_connect(int fd, uint32_t ctl_id) {
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (auto& s : g_ctl_sockets) {
    if (s.fd == fd) {
      s.ctl_id = ctl_id;
      if (ctl_id == kNstatCtlId) {
        int buf = 512 * 1024;
        setsockopt(s.fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        setsockopt(s.peer, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
        g_has_nstat.store(true, std::memory_order_release);
      }
      return;
    }
  }
}

void ctl_close(int fd) {
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  g_pair_ends.erase(fd);
  for (size_t i = 0; i < g_ctl_sockets.size(); ++i) {
    if (g_ctl_sockets[i].fd == fd) {
      if (g_ctl_sockets[i].peer >= 0) close(g_ctl_sockets[i].peer);
      g_ctl_sockets.erase(g_ctl_sockets.begin() + i);
      break;
    }
  }
  bool any = false;
  for (const auto& s : g_ctl_sockets)
    if (s.ctl_id == kNstatCtlId) { any = true; break; }
  g_has_nstat.store(any, std::memory_order_release);
}

// Darwin ntstat wire protocol layouts and message identifiers, from XNU bsd/net/ntstat.h.
// TcpDesc::tail_pad[32] is locally inferred padding to cover fields added to
// nstat_tcp_descriptor in macOS 27 (xnu-13432) so NetworkStatistics.framework accepts the record.
namespace ntstat {

struct Hdr {
  uint64_t context;
  uint32_t type;
  uint16_t length;
  uint16_t flags;
};
static_assert(sizeof(Hdr) == 16);

struct Counts {
  uint64_t rxpackets, rxbytes, txpackets, txbytes;
  uint64_t cell_rxbytes, cell_txbytes, wifi_rxbytes, wifi_txbytes, wired_rxbytes, wired_txbytes;
  uint32_t rxdup, rxooo, txretrans, conn_att, conn_succ, min_rtt, avg_rtt, var_rtt;
};
static_assert(sizeof(Counts) == 112);

struct ActivityBitmap {
  uint64_t start;
  uint64_t bitmap[2];
};
static_assert(sizeof(ActivityBitmap) == 24);

struct TrafficStats {
  uint64_t rxpackets, rxbytes, txpackets, txbytes;
  ActivityBitmap bitmap;
};
static_assert(sizeof(TrafficStats) == 56);

struct DetailedCounts {
  TrafficStats media[7];  // total, cell, wifi_infra, wifi_non_infra, wired, bt, alt
  uint64_t rxdup, rxooo, txretrans;
  uint32_t min_rtt, avg_rtt, var_rtt, xtra_flags;
  uint8_t xtra_uuid[16];
};
static_assert(sizeof(DetailedCounts) == 448);

struct TcpDesc {
  uint64_t upid, eupid, start_timestamp, timestamp, rx_transfer_size, tx_transfer_size;
  ActivityBitmap activity_bitmap;
  uint32_t ifindex, state;
  uint32_t sndbufsize, sndbufused, rcvbufsize, rcvbufused;
  uint32_t txunacked, txwindow, txcwindow, traffic_class, traffic_mgt_flags;
  uint32_t pid, epid;
  uint8_t local[28];
  uint8_t remote[28];
  char cc_algo[16];
  char pname[64];
  uint8_t uuid[16], euuid[16], vuuid[16], fuuid[16];
  uint32_t persona_id, uid, connstatus, ifnet_properties;
  uint8_t fallback_mode, reserved[3];
  uint8_t tail_pad[32];  // accommodate newer Darwin nstat_tcp_descriptor trailing fields
};
static_assert(sizeof(TcpDesc) == 376);

struct UdpDesc {
  uint64_t upid, eupid, start_timestamp, timestamp;
  ActivityBitmap activity_bitmap;
  uint8_t local[28];
  uint8_t remote[28];
  uint32_t ifindex;
  uint32_t rcvbufsize, rcvbufused, traffic_class;
  uint32_t pid;
  char pname[64];
  uint32_t epid;
  uint8_t uuid[16], euuid[16], vuuid[16], fuuid[16];
  uint32_t persona_id, uid, ifnet_properties;
  uint8_t fallback_mode, reserved[3];
};
static_assert(sizeof(UdpDesc) == 280);

struct MsgAdded {
  Hdr hdr;
  uint64_t srcref;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgAdded) == 32);

struct MsgRemoved {
  Hdr hdr;
  uint64_t srcref;
};
static_assert(sizeof(MsgRemoved) == 24);

struct MsgCounts {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  Counts counts;
};
static_assert(sizeof(MsgCounts) == 144);

struct MsgDescHdr {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgDescHdr) == 40);

struct MsgUpdateHdr {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  Counts counts;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgUpdateHdr) == 152);

struct MsgDetailsHdr {
  Hdr hdr;
  uint64_t srcref;
  uint64_t event_flags;
  DetailedCounts counts;
  uint32_t provider;
  uint8_t reserved[4];
};
static_assert(sizeof(MsgDetailsHdr) == 488);

constexpr uint32_t kWifiNonLocal = 0x00000008u | 0x00001000u | 0x00010000u;  // WIFI | NON_LOCAL | WIFI_INFRA
constexpr uint64_t kSrcRefAll = ~0ull;

uint64_t make_srcref(uint32_t provider, int32_t pid) {
  return (static_cast<uint64_t>(provider) << 32) | static_cast<uint32_t>(pid);
}

void send_pkt(int peer, const void* data, size_t len) {
  if (peer >= 0 && len > 0) send(peer, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
}

void send_success(int peer, uint64_t ctx) {
  Hdr h{ctx, 0 /*NSTAT_MSG_TYPE_SUCCESS*/, sizeof(Hdr), 0};
  send_pkt(peer, &h, sizeof h);
}

void fill_counts(Counts& c, uint64_t rxb, uint64_t txb, uint64_t rxp, uint64_t txp) {
  c = {};
  c.rxpackets = rxp;
  c.rxbytes = rxb;
  c.txpackets = txp;
  c.txbytes = txb;
  c.wifi_rxbytes = rxb;
  c.wifi_txbytes = txb;
}

void fill_detailed(DetailedCounts& d, uint64_t rxb, uint64_t txb, uint64_t rxp, uint64_t txp) {
  d = {};
  auto set = [&](TrafficStats& ts) {
    ts.rxpackets = rxp;
    ts.rxbytes = rxb;
    ts.txpackets = txp;
    ts.txbytes = txb;
  };
  set(d.media[0]);  // ms_total
  set(d.media[2]);  // ms_wifi_infra
}

void fill_sockaddr_in(uint8_t (&dst)[28], uint32_t ip_be, uint16_t port_be) {
  memset(dst, 0, sizeof dst);
  dst[0] = 16;
  dst[1] = 2;  // AF_INET
  memcpy(dst + 2, &port_be, 2);
  memcpy(dst + 4, &ip_be, 4);
}

void fill_tcp_desc(TcpDesc& d, const proc::NetSnapshot& s) {
  d = {};
  uint64_t now = commpage::absolute_time();
  d.upid = static_cast<uint64_t>(s.pid);
  d.eupid = d.upid;
  d.start_timestamp = proc::start_abstime_of(s.pid);
  d.timestamp = now;
  d.ifindex = kInterfaceIndex;
  d.state = 0;  // unspecified aggregate state
  d.pid = static_cast<uint32_t>(s.pid);
  d.epid = d.pid;
  // Per-process aggregates have no single endpoint; report unspecified AF_INET addresses.
  fill_sockaddr_in(d.local, 0, 0);
  fill_sockaddr_in(d.remote, 0, 0);
  snprintf(d.pname, sizeof d.pname, "%s", s.comm);
  d.uid = s.uid;
  d.ifnet_properties = kWifiNonLocal;
}

void fill_udp_desc(UdpDesc& d, const proc::NetSnapshot& s) {
  d = {};
  uint64_t now = commpage::absolute_time();
  d.upid = static_cast<uint64_t>(s.pid);
  d.eupid = d.upid;
  d.start_timestamp = proc::start_abstime_of(s.pid);
  d.timestamp = now;
  fill_sockaddr_in(d.local, 0, 0);
  fill_sockaddr_in(d.remote, 0, 0);
  d.ifindex = kInterfaceIndex;
  d.pid = static_cast<uint32_t>(s.pid);
  snprintf(d.pname, sizeof d.pname, "%s", s.comm);
  d.epid = d.pid;
  d.uid = s.uid;
  d.ifnet_properties = kWifiNonLocal;
}

bool is_announced(const CtlSocket& s, uint64_t ref) {
  return std::find(s.announced.begin(), s.announced.end(), ref) != s.announced.end();
}

bool is_removed(const CtlSocket& s, uint64_t ref) {
  return std::find(s.removed.begin(), s.removed.end(), ref) != s.removed.end();
}

void ensure_announced(CtlSocket& s, uint32_t provider, uint64_t filter, uint64_t ref) {
  if (is_announced(s, ref)) return;
  s.announced.push_back(ref);
  if (filter & 0x0000000000100000ull /*NSTAT_FILTER_SUPPRESS_SRC_ADDED*/) return;
  MsgAdded msg{};
  msg.hdr = {0, 10001 /*NSTAT_MSG_TYPE_SRC_ADDED*/, sizeof msg, 0};
  msg.srcref = ref;
  msg.provider = provider;
  send_pkt(s.peer, &msg, sizeof msg);
}

void emit_source(int peer, uint32_t reply_type, uint64_t ctx, uint32_t provider,
                 const proc::NetSnapshot& sn) {
  bool tcp = (provider == 2);
  uint64_t rxb = tcp ? sn.tcp_rx_bytes : sn.udp_rx_bytes;
  uint64_t txb = tcp ? sn.tcp_tx_bytes : sn.udp_tx_bytes;
  uint64_t rxp = tcp ? sn.tcp_rx_packets : sn.udp_rx_packets;
  uint64_t txp = tcp ? sn.tcp_tx_packets : sn.udp_tx_packets;
  uint64_t ref = make_srcref(provider, sn.pid);

  if (reply_type == 10004 /*SRC_COUNTS*/) {
    MsgCounts msg{};
    msg.hdr = {ctx, 10004, sizeof msg, 0};
    msg.srcref = ref;
    fill_counts(msg.counts, rxb, txb, rxp, txp);
    send_pkt(peer, &msg, sizeof msg);
    return;
  }
  uint8_t buf[sizeof(MsgDetailsHdr) + sizeof(TcpDesc)] = {};
  size_t hsz = 0;
  if (reply_type == 10003 /*SRC_DESC*/) {
    MsgDescHdr h{};
    h.srcref = ref;
    h.provider = provider;
    hsz = sizeof h;
    memcpy(buf, &h, hsz);
  } else if (reply_type == 10006 /*SRC_UPDATE*/) {
    MsgUpdateHdr h{};
    h.srcref = ref;
    h.provider = provider;
    fill_counts(h.counts, rxb, txb, rxp, txp);
    hsz = sizeof h;
    memcpy(buf, &h, hsz);
  } else if (reply_type == 10008 /*SRC_DETAILS*/) {
    MsgDetailsHdr h{};
    h.srcref = ref;
    h.provider = provider;
    fill_detailed(h.counts, rxb, txb, rxp, txp);
    hsz = sizeof h;
    memcpy(buf, &h, hsz);
  } else {
    return;
  }
  size_t dsz = tcp ? sizeof(TcpDesc) : sizeof(UdpDesc);
  if (tcp) {
    TcpDesc td{};
    fill_tcp_desc(td, sn);
    memcpy(buf + hsz, &td, dsz);
  } else {
    UdpDesc ud{};
    fill_udp_desc(ud, sn);
    memcpy(buf + hsz, &ud, dsz);
  }
  Hdr hdr{ctx, reply_type, static_cast<uint16_t>(hsz + dsz), 0};
  memcpy(buf, &hdr, sizeof hdr);
  send_pkt(peer, buf, hsz + dsz);
}

void handle_message(CtlSocket& s, const uint8_t* data, size_t len) {
  if (len < sizeof(Hdr)) return;
  Hdr hdr{};
  memcpy(&hdr, data, sizeof hdr);
  const bool self_only = identity::ios() && proc::cred().euid != 0;
  const int32_t self_pid = proc::self_pid();

  auto snapshot_all = [&]() {
    std::vector<proc::NetSnapshot> snaps(proc::kMaxProcs);
    int n = proc::snapshot_net(snaps.data(), proc::kMaxProcs);
    snaps.resize(n);
    return snaps;
  };

  auto matches = [&](const NstatWatch& w, const proc::NetSnapshot& sn) {
    if (self_only && sn.pid != self_pid) return false;
    if (w.target_pid > 0 && sn.pid != w.target_pid) return false;
    if (is_removed(s, make_srcref(w.provider, sn.pid))) return false;
    if (w.provider == 2) return (sn.tcp_rx_bytes | sn.tcp_tx_bytes) != 0;
    if (w.provider == 4) return (sn.udp_rx_bytes | sn.udp_tx_bytes) != 0;
    return false;
  };

  switch (hdr.type) {
    case 1002: {  // NSTAT_MSG_TYPE_ADD_ALL_SRCS
      if (len < 36) break;
      uint64_t filter = 0;
      uint32_t provider = 0;
      int32_t target_pid = 0;
      memcpy(&filter, data + 16, 8);
      memcpy(&provider, data + 32, 4);
      if (len >= 40) memcpy(&target_pid, data + 36, 4);
      if (provider == 2 || provider == 4) {
        std::erase_if(s.removed, [provider](uint64_t ref) { return (ref >> 32) == provider; });
        bool dup = false;
        for (auto& w : s.watches) {
          if (w.provider == provider) {
            w.filter = filter;
            w.target_pid = target_pid;
            dup = true;
            break;
          }
        }
        if (!dup) s.watches.push_back(NstatWatch{provider, filter, target_pid});
        auto snaps = snapshot_all();
        for (const auto& sn : snaps) {
          if (!matches(NstatWatch{provider, filter, target_pid}, sn)) continue;
          uint64_t ref = make_srcref(provider, sn.pid);
          ensure_announced(s, provider, filter, ref);
        }
      }
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
    }
    case 1003: {  // NSTAT_MSG_TYPE_REM_SRC
      if (len >= 24) {
        uint64_t ref = 0;
        memcpy(&ref, data + 16, 8);
        std::erase(s.announced, ref);
        if (!is_removed(s, ref)) s.removed.push_back(ref);
        MsgRemoved rem{{0, 10002, sizeof rem, 0}, ref};
        send_pkt(s.peer, &rem, sizeof rem);
      }
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
    }
    case 1004:  // NSTAT_MSG_TYPE_QUERY_SRC
    case 1005:  // NSTAT_MSG_TYPE_GET_SRC_DESC
    case 1007:  // NSTAT_MSG_TYPE_GET_UPDATE
    case 1009: {  // NSTAT_MSG_TYPE_GET_DETAILS
      if (len < 24) break;
      uint64_t srcref = 0;
      memcpy(&srcref, data + 16, 8);
      uint32_t rtype = hdr.type == 1004 ? 10004 : hdr.type == 1005 ? 10003 : hdr.type == 1007 ? 10006 : 10008;
      auto snaps = snapshot_all();
      if (srcref == kSrcRefAll) {
        for (const auto& w : s.watches) {
          for (const auto& sn : snaps) {
            if (!matches(w, sn)) continue;
            uint64_t ref = make_srcref(w.provider, sn.pid);
            ensure_announced(s, w.provider, w.filter, ref);
            emit_source(s.peer, rtype, 0, w.provider, sn);
          }
        }
        if (hdr.context) send_success(s.peer, hdr.context);
      } else {
        uint32_t prov = static_cast<uint32_t>(srcref >> 32);
        int32_t pid = static_cast<int32_t>(srcref & 0xffffffffu);
        bool sent_one = false;
        if ((!self_only || pid == self_pid) && !is_removed(s, srcref)) {
          for (const auto& sn : snaps) {
            if (sn.pid == pid && (prov == 2 || prov == 4)) {
              emit_source(s.peer, rtype, hdr.context, prov, sn);
              sent_one = true;
              break;
            }
          }
        }
        if (!sent_one && hdr.context) send_success(s.peer, hdr.context);
      }
      break;
    }
    case 1008: {  // NSTAT_MSG_TYPE_SUBSCRIBE_SYSINFO
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
    }
    default:
      if (hdr.context) send_success(s.peer, hdr.context);
      break;
  }
}

}  // namespace ntstat

// Local datagram sockets. Darwin puts a datagram straight into its receiver's buffer: where
// that is full, the send fails at once with ENOBUFS, blocking socket or not (the datagram is
// dropped); Linux's blocks. launchd logs into the syslog socket it holds for logd before
// logd runs: on Linux it would wait there for ever. Asked of the socket itself, as a
// descriptor can be duplicated, passed or replaced in ways a table here would miss.
bool local_dgram(int fd) {
  int v = 0;
  socklen_t n = sizeof v;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &v, &n) != 0 || v != AF_UNIX) return false;
  n = sizeof v;
  return getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &n) == 0 && v == SOCK_DGRAM;
}

bool fill_random(uint8_t* dst, size_t n) {
  uint8_t tmp[16];
  if (n > sizeof tmp) return false;
  size_t got = 0;
  while (got < n) {
    ssize_t r = getrandom(tmp + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  memcpy(dst, tmp, n);
  return true;
}

// Darwin's sockaddr_un: length and family bytes, then a path of up to 104 bytes.
constexpr uint32_t kDarwinUnixPath = 104;
constexpr uint32_t kDarwinUnixSize = 2 + kDarwinUnixPath;
// The largest address a guest buffer receives (sockaddr_un; sockaddr_in6 is 28 bytes).
constexpr uint32_t kAddressMax = kDarwinUnixSize;

// Privileged loopback datagram ports. An iPhone's 127.0.0.1 is reachable from the device
// alone, and its root may bind any port. Android's loopback is shared by every app on the
// phone, and an app may not bind a port below 1024 (ip_unprivileged_port_start). So a guest
// UDP socket bound to 127.0.0.1 at a port below 1024 is a local datagram socket named
// <shm dir>/udp<port>, which no other app can reach (the app's data directory is its own) and
// which is this boot's alone (path::shm_dir, which a boot empties and --scratch moves). A UDP
// socket that sends or connects to such a port becomes one too, whether or not the port has
// a server yet, with a name of its own for the answers; a datagram for a port that has no
// server is dropped, as UDP's. Every address given back to the guest for these reads
// 127.0.0.1:<port>. Other loopback addresses and ports stay the host's. (A resolver at
// 127.0.0.1:53 for mDNSResponder, #210.)
constexpr char kLoPrefix[] = "/udp";
constexpr uint32_t kLoPrivileged = 1024;
constexpr uint32_t kLoopback = 0x7f000001;

// Where the parent would leave too little room even for one of the reply ports, use
// its directory descriptor (as read_local does). The /./ distinguishes the returned
// address from a guest Unix socket. No descriptor number needs to agree across processes.
struct LoDir {
  int fd = -1;
  ~LoDir() { if (fd >= 0) close(fd); }
};

bool lo_name(uint32_t port, sockaddr_un* un, socklen_t* len, LoDir& dir) {
  un->sun_family = AF_UNIX;
  int n;
  if (strlen(path::shm_dir()) + sizeof kLoPrefix + 5 <= sizeof un->sun_path) {
    n = snprintf(un->sun_path, sizeof un->sun_path, "%s%s%u", path::shm_dir(), kLoPrefix, port);
  } else {
    if (dir.fd < 0) dir.fd = open(path::shm_dir(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dir.fd < 0) return false;
    n = snprintf(un->sun_path, sizeof un->sun_path, "/proc/self/fd/%d/.%s%u", dir.fd, kLoPrefix, port);
  }
  if (n < 0 || static_cast<size_t>(n) >= sizeof un->sun_path) { errno = ENAMETOOLONG; return false; }
  *len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + n + 1);
  return true;
}

// The port a host local socket name stands for, or -1 where it is not one of these.
int lo_port(const char* name, size_t room) {
  std::string_view p(name, strnlen(name, room));
  std::string_view dir(path::shm_dir()), prefix(kLoPrefix);
  if (p.starts_with(dir)) {
    p.remove_prefix(dir.size());
  } else {
    constexpr std::string_view fds = "/proc/self/fd/";
    if (!p.starts_with(fds)) return -1;
    p.remove_prefix(fds.size());
    size_t digits = p.find_first_not_of("0123456789");
    if (!digits || digits == p.npos || p.substr(digits, 2) != "/.") return -1;
    p.remove_prefix(digits + 2);
  }
  if (!p.starts_with(prefix) || p.size() == prefix.size()) return -1;
  p.remove_prefix(prefix.size());
  uint32_t port = 0;
  for (char c : p) {
    if (c < '0' || c > '9' || (port = port * 10 + (c - '0')) > 65535) return -1;
  }
  return static_cast<int>(port);
}

// The port of a socket made into one of these, or -1.
int lo_bound_port(int fd) {
  sockaddr_un un{};
  socklen_t len = sizeof un;
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&un), &len) != 0 || un.sun_family != AF_UNIX) return -1;
  return lo_port(un.sun_path, len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0);
}

bool inet_udp(int fd) {
  int v = 0;
  socklen_t n = sizeof v;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &v, &n) != 0 || v != AF_INET) return false;
  n = sizeof v;
  return getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &n) == 0 && v == SOCK_DGRAM;
}

// A name left by a socket that is gone: nothing answers a connect to it.
bool lo_stale(const sockaddr_un& un, socklen_t len) {
  int probe = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  bool stale = probe >= 0 && connect(probe, reinterpret_cast<const sockaddr*>(&un), len) != 0 &&
               errno == ECONNREFUSED;
  if (probe >= 0) close(probe);
  return stale;
}

// A private port has one bound socket, even across dup. Linux forgets a connected
// Unix datagram peer when it closes. Keep the destination by local port for the
// next send (inherited on fork, with no lock to inherit from another thread).
std::atomic<uint16_t> g_lo_peers[65536]{};
std::atomic<bool> g_has_loopback{false};

// Puts a local datagram socket named for `port` (0: a free one above 49151) in fd's place,
// keeping its descriptor flags and status and its time limits. Returns 0 or a Darwin errno.
int lo_convert(int fd, uint32_t port) {
  if (mkdir(path::shm_dir(), 0777) != 0 && errno != EEXIST) return d::err(errno);
  int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (s < 0) return d::err(errno);
  for (int opt : {SO_RCVTIMEO, SO_SNDTIMEO}) {
    timeval limit{};
    socklen_t n = sizeof limit;
    if (getsockopt(fd, SOL_SOCKET, opt, &limit, &n) == 0) setsockopt(s, SOL_SOCKET, opt, &limit, n);
  }
  LoDir dir;
  sockaddr_un un{};
  socklen_t len = 0;
  uint32_t bound = 0;
  int error = EADDRINUSE;
  for (int attempt = 0; attempt < 64 && !bound; ++attempt) {
    uint32_t p = port;
    if (!p) {
      uint16_t r = 0;
      if (getrandom(&r, sizeof r, 0) != sizeof r) r = static_cast<uint16_t>(attempt * 977);
      p = 49152 + r % 16384;
    }
    if (!lo_name(p, &un, &len, dir)) { error = errno; break; }
    if (bind(s, reinterpret_cast<sockaddr*>(&un), len) == 0) { bound = p; break; }
    if ((error = errno) != EADDRINUSE) break;
    if (lo_stale(un, len) && unlink(un.sun_path) == 0 && bind(s, reinterpret_cast<sockaddr*>(&un), len) == 0) {
      bound = p;
      break;
    }
    if (port) break;
  }
  if (!bound) {
    close(s);
    return d::err(error);
  }
  // The process's other descriptors for the socket (dup before its first datagram) are
  // the new socket too, as they share one socket under Darwin. (Another process's, after a
  // fork, keep the old one.)
  std::vector<int> aliases;
  struct stat old{};
  if (fstat(fd, &old) != 0) {
    int e = errno;
    unlink(un.sun_path);
    close(s);
    return d::err(e);
  }
  {
    if (DIR* dir = opendir("/proc/self/fd")) {
      while (dirent* e = readdir(dir)) {
        int other = atoi(e->d_name);
        struct stat st{};
        if (e->d_name[0] == '.' || other == fd || other == dirfd(dir) || other == s) continue;
        if (fstat(other, &st) == 0 && st.st_ino == old.st_ino && st.st_dev == old.st_dev) aliases.push_back(other);
      }
      closedir(dir);
    }
  }
  int status = fcntl(fd, F_GETFL);
  // Set status before publishing any duplicate. Descriptor flags are per fd.
  if (status < 0 || ((status & O_NONBLOCK) && fcntl(s, F_SETFL, O_NONBLOCK) < 0)) {
    int e = errno;
    unlink(un.sun_path);
    close(s);
    return d::err(e);
  }
  g_lo_peers[bound] = 0;
  g_has_loopback = true;
  aliases.insert(aliases.begin(), fd);
  for (size_t i = 0; i < aliases.size(); ++i) {
    int flags = fcntl(aliases[i], F_GETFD);
    struct stat current{};
    bool same = flags >= 0 && !fstat(aliases[i], &current) &&
                current.st_dev == old.st_dev && current.st_ino == old.st_ino;
    if (!same || dup3(s, aliases[i], (flags & FD_CLOEXEC) ? O_CLOEXEC : 0) < 0) {
      if (i) continue;  // an alias closed meanwhile
      int e = same ? errno : EBADF;
      unlink(un.sun_path);
      close(s);
      return d::err(e);
    }
    kevent::fd_replaced(aliases[i]);
  }
  close(s);
  return 0;
}

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes. A local
// (AF_UNIX) address names a guest path, which is the host path under the root.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;
  int dir = -1;  // a local address's directory, where its host path is too long (read_local)

  LoDir lo_dir;
  Address() = default;
  Address(const Address&) = delete;
  Address& operator=(const Address&) = delete;
  ~Address() {
    if (dir >= 0) close(dir);
  }

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  // for_bind: the address a socket is bound to (a last symbolic link is not followed).
  int read(uint64_t addr, uint32_t size, bool for_bind = false) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    if (src[1] == 1) return read_local(reinterpret_cast<const char*>(src + 2), size - 2, for_bind);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  // The guest path, resolved inside the root (symbolic links included; unlike other paths,
  // never to one of the host's device nodes): connect and send follow a last link to the
  // socket, bind does not, as Darwin's. Where the host path does not fit Linux's sun_path
  // (108 bytes, of which the root takes its share), the address names the socket through
  // its directory, held open while the address lives: /proc/self/fd/N/name.
  int read_local(const char* guest, uint32_t room, bool for_bind) {
    auto& un = reinterpret_cast<sockaddr_un&>(storage);
    un.sun_family = AF_UNIX;
    room = std::min(room, kDarwinUnixPath);
    size_t n = strnlen(guest, room);
    if (n == 0) {  // unnamed
      len = offsetof(sockaddr_un, sun_path);
      return 0;
    }
    char name[kDarwinUnixPath + 1];
    memcpy(name, guest, n);
    name[n] = 0;
    char ignored[path::kMax], resolved[path::kMax];
    if (int e = path::resolve(name, !for_bind, ignored, resolved)) return e;
    std::string host(path::root(), path::root_len());
    host += resolved;
    if (host.size() < sizeof un.sun_path) {
      memcpy(un.sun_path, host.c_str(), host.size() + 1);
      len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + host.size() + 1);
      return 0;
    }
    size_t slash = host.rfind('/');
    std::string parent = host.substr(0, slash ? slash : 1);
    dir = open(parent.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return d::err(errno);
    int m = snprintf(un.sun_path, sizeof un.sun_path, "/proc/self/fd/%d/%s", dir,
                     host.c_str() + slash + 1);
    if (m < 0 || static_cast<size_t>(m) >= sizeof un.sun_path) return d::ENAMETOOLONG_;
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + m + 1);
    return 0;
  }

  void write(void* dst, uint32_t* size) {
    if (storage.ss_family == AF_UNIX) {
      const auto& un = reinterpret_cast<const sockaddr_un&>(storage);
      int port = lo_port(un.sun_path, len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0);
      if (port < 0) return write_local(dst, size);
      uint8_t in[16] = {16, 2, uint8_t(port >> 8), uint8_t(port), 127, 0, 0, 1};
      memcpy(dst, in, std::min(*size, 16u));
      *size = 16;
      return;
    }
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(*size, len));
    *size = len;
  }

  // The guest's name for a host path under the root; outside it, unnamed, or named through
  // its directory (read_local), no path.
  void write_local(void* dst, uint32_t* size) {
    const auto& un = reinterpret_cast<const sockaddr_un&>(storage);
    uint8_t out[kDarwinUnixSize] = {};
    uint32_t n = 2;
    size_t have = len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0;
    std::string_view host(un.sun_path, strnlen(un.sun_path, have));
    std::string_view root(path::root(), path::root_len());
    if (!host.empty() && host.starts_with(root) &&
        (host.size() == root.size() || host[root.size()] == '/')) {
      std::string_view guest = host.substr(root.size());
      if (guest.empty()) guest = "/";
      if (guest.size() < kDarwinUnixPath) {
        memcpy(out + 2, guest.data(), guest.size());
        n = static_cast<uint32_t>(2 + guest.size() + 1);
      }
    }
    out[0] = static_cast<uint8_t>(n);
    out[1] = 1;
    memcpy(dst, out, std::min(*size, n));
    *size = n;
  }
};

// Whether a connection's peer is this device itself: 127.0.0.0/8, ::1, or the former mapped
// into IPv6.
bool loopback(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a6) || (IN6_IS_ADDR_V4MAPPED(&a6) && a6.s6_addr[12] == 127);
  }
  return true;  // not an Internet socket: nothing arrives from outside
}

// A datagram socket's bind, connect or send to `dst` on a private loopback port (lo_convert):
// makes the socket one where needed and dst its local name (an AF_UNIX address, lo_routed).
// *done: the bind is made. Returns 0 or a Darwin errno.
int lo_route(int fd, Address& dst, bool binding, bool* done) {
  *done = false;
  // Without its network (Wi-Fi off in iOS) en0 has no route: only the device itself is in reach.
  if (!binding && wifi::offline() && (dst.storage.ss_family == AF_INET || dst.storage.ss_family == AF_INET6) &&
      !loopback(dst.storage))
    return d::err(ENETUNREACH);
  if (dst.storage.ss_family != AF_INET) return 0;
  const auto& in = reinterpret_cast<const sockaddr_in&>(dst.storage);
  uint32_t port = ntohs(in.sin_port), ip = ntohl(in.sin_addr.s_addr);
  bool loop = ip == kLoopback;
  if (!binding && !loop) {
    // Most datagrams: only a socket already made private has anything to refuse.
    int domain = 0;
    socklen_t n = sizeof domain;
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &n) == 0 && domain == AF_UNIX && lo_bound_port(fd) >= 0)
      return d::err(ENETUNREACH);  // nothing but the device itself is reachable from it
    return 0;
  }
  int own = lo_bound_port(fd);
  if (binding) {
    if (own >= 0) return d::EINVAL_;
    // Loopback addresses only: a wildcard bind (configd's DHCP client on 68, timed's NTP on
    // 123) is for the network outside, which such a socket could not reach.
    if (!port || port >= kLoPrivileged || !loop || !inet_udp(fd)) return 0;
    *done = true;
    return lo_convert(fd, port);
  }
  if (own < 0) {
    // A private port makes the socket private, before its server is there too (a resolver's
    // client asks again on the same socket); any other port is the host's.
    if (!port || port >= kLoPrivileged || !inet_udp(fd)) return 0;
    // A socket already bound keeps its port where it can, for the answers.
    sockaddr_in self{};
    socklen_t self_len = sizeof self;
    uint32_t keep = getsockname(fd, reinterpret_cast<sockaddr*>(&self), &self_len) == 0 &&
                    self.sin_family == AF_INET ? ntohs(self.sin_port) : 0;
    int e = lo_convert(fd, keep);
    if (e && keep) e = lo_convert(fd, 0);
    if (e) return e;
  }
  auto& un = reinterpret_cast<sockaddr_un&>(dst.storage);
  return lo_name(port, &un, &dst.len, dst.lo_dir) ? 0 : d::err(errno);
}

bool lo_routed(const Address& dst) { return dst.storage.ss_family == AF_UNIX && dst.dir < 0 && lo_port(
    reinterpret_cast<const sockaddr_un&>(dst.storage).sun_path, sizeof(sockaddr_un) - offsetof(sockaddr_un, sun_path)) >= 0; }

// Keep MSG_NOSIGNAL on the Linux calls. Only the final result of a guest
// send can post SIGPIPE, never a retry or an internal transport write.
Sys guest_send_result(int fd, uint32_t flags, const Address& dst, bool dgram, long r, size_t size) {
  if (r >= 0) return Sys::ok(r);
  const int error = errno;
  // A private UDP port without a server drops the datagram.
  if ((error == ENOENT || error == ECONNREFUSED) && lo_routed(dst)) return Sys::ok(size);
  if (error == EAGAIN && dgram) return Sys::fail(d::err(ENOBUFS));
  if (error != EPIPE || is_inert_ctl(fd)) return Sys::fail(d::err(error));

  // Linux also uses EPIPE for a stream that has never connected. Darwin
  // reports ENOTCONN there. A dup or fork must see the same socket state.
  const int state = socket_flags::get(fd);
  if (state >= 0 && (state & socket_flags::Unconnected)) return Sys::fail(d::err(ENOTCONN));
  // A Unix stream peer that shut down only its reader can still reply.
  // XNU accepts the bytes, which that reader discards. Linux gives EPIPE
  // for both this case and a local SHUT_WR, so remember the latter on dup.
  if (state >= 0 && !(state & socket_flags::WriteShut)) {
    int domain = 0, type = 0;
    socklen_t len = sizeof(int);
    if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && domain == AF_UNIX &&
        !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) && type == SOCK_STREAM &&
        !net_stream_disconnected(fd)) return Sys::ok(size);
  }
  constexpr uint32_t kMsgNoSignal = 0x80000;  // Darwin sys/socket.h
  if (state >= 0 && !(state & socket_flags::NoPipe) && !(flags & kMsgNoSignal))
    guest_post_sigpipe();
  return Sys::fail(d::EPIPE_);
}

// A connect to a private port: a port with no server is refused at once (Darwin's UDP
// connect succeeds, and the first answer after it is the refusal); the socket keeps the port
// for its sends all the same (net_lo_reconnect).
Sys lo_connected(int fd, const Address& dst, Sys r) {
  if (!lo_routed(dst)) return r;
  int own = lo_bound_port(fd);
  int port = lo_port(reinterpret_cast<const sockaddr_un&>(dst.storage).sun_path, sizeof(sockaddr_un::sun_path));
  if (own >= 0 && port > 0) g_lo_peers[own] = static_cast<uint16_t>(port);
  if (r.err == d::err(ENOENT)) return Sys::fail(d::err(ECONNREFUSED));
  return r;
}

int message_flags(uint32_t flags) {
  return ((flags & 0x1) ? MSG_OOB : 0) | ((flags & 2) ? MSG_PEEK : 0) |
         ((flags & 0x40) ? MSG_WAITALL : 0) | ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Control messages: Darwin's header is 32-bit length, level, type (data at 12, each
// message 4-byte aligned); Linux's has a size_t length (data at 16, 8-byte aligned). Of
// them only descriptors (SOL_SOCKET 0xffff, SCM_RIGHTS 1) pass, as host descriptors are
// the guest's.
constexpr int kDarwinSolSocket = 0xffff;
constexpr uint32_t kDarwinCmsgHeader = 12;
constexpr uint32_t kMaxPassedFds = 253;  // Linux's SCM_MAX_FD
constexpr uint32_t darwin_cmsg_align(uint32_t n) { return (n + 3) & ~3u; }

// The guest's control messages as Linux's, into `out` (room for kMaxPassedFds). Returns
// 0 or a Darwin errno.
int control_to_host(uint64_t addr, uint32_t len, std::vector<uint8_t>& out) {
  if (!vm::range_in_guest(addr, len)) return d::EFAULT_;
  const uint8_t* p = gp<uint8_t>(addr);
  std::vector<int> fds;
  fds.reserve(kMaxPassedFds);
  for (uint32_t at = 0; at + kDarwinCmsgHeader <= len;) {
    uint32_t clen;
    int32_t level, type;
    memcpy(&clen, p + at, 4);
    memcpy(&level, p + at + 4, 4);
    memcpy(&type, p + at + 8, 4);
    if (clen < kDarwinCmsgHeader || clen > len - at) return d::EINVAL_;
    if (level != kDarwinSolSocket || type != SCM_RIGHTS) return d::ENOTSUP_;
    uint32_t count = (clen - kDarwinCmsgHeader) / 4;
    if (count > kMaxPassedFds - fds.size()) return d::EINVAL_;
    for (uint32_t i = 0; i < count; ++i) {
      int fd;
      memcpy(&fd, p + at + kDarwinCmsgHeader + 4 * i, 4);
      if (proc::is_kernel_fd(fd)) return d::EBADF_;
      if (torch::is_writable_fd(fd)) return d::EPERM_;
      fds.push_back(fd);
    }
    at += darwin_cmsg_align(clen);
  }
  if (fds.empty()) return 0;
  out.assign(CMSG_SPACE(fds.size() * sizeof(int)), 0);
  auto* c = reinterpret_cast<cmsghdr*>(out.data());
  c->cmsg_len = CMSG_LEN(fds.size() * sizeof(int));
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  memcpy(CMSG_DATA(c), fds.data(), fds.size() * sizeof(int));
  return 0;
}

// Linux's received control messages into the guest's buffer as Darwin's; descriptors
// that do not fit are closed and the message marked truncated. Returns the bytes written.
uint32_t control_to_guest(msghdr& msg, uint8_t* dst, uint32_t room, bool* truncated) {
  uint32_t at = 0;
  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
    size_t n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    const int* fds = reinterpret_cast<const int*>(CMSG_DATA(c));
    size_t fit = room >= at + kDarwinCmsgHeader ? (room - at - kDarwinCmsgHeader) / 4 : 0;
    fit = std::min(fit, n);
    for (size_t i = fit; i < n; ++i) close(fds[i]);
    if (fit < n) *truncated = true;
    if (!fit) continue;
    uint32_t clen = static_cast<uint32_t>(kDarwinCmsgHeader + fit * 4);
    int32_t level = kDarwinSolSocket, type = SCM_RIGHTS;
    memcpy(dst + at, &clen, 4);
    memcpy(dst + at + 4, &level, 4);
    memcpy(dst + at + 8, &type, 4);
    memcpy(dst + at + kDarwinCmsgHeader, fds, fit * 4);
    for (size_t i = 0; i < fit; ++i) set_inert_ctl(fds[i], false);
    at = std::min(room, darwin_cmsg_align(clen) + at);
  }
  if (msg.msg_flags & MSG_CTRUNC) *truncated = true;
  return at;
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout.
Sys socket_message(int fd, uint64_t addr, uint32_t guest_flags, bool receive) {
  const int flags = message_flags(guest_flags);
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  auto& h = *gp<Header>(addr);
  if (h.count <= 0 || h.count > 1024) return Sys::fail(d::EMSGSIZE_);
  if (h.count > 0) {
    uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
    if (!vm::range_in_guest(iov_addr, static_cast<uint64_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    for (int32_t i = 0; i < h.count; ++i) {
      uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
      if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len))
        return Sys::fail(d::EFAULT_);
    }
  }
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, kAddressMax))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    } else {
      bool done;
      if (int e2 = lo_route(fd, peer, false, &done)) return Sys::fail(e2);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  std::vector<uint8_t> control;
  if (!receive) {
    if (net_ctl_fd(fd)) {
      std::vector<uint8_t> flat;
      for (int32_t i = 0; i < h.count; ++i) {
        if (h.iov[i].iov_len > 65536 - flat.size()) return Sys::fail(d::EINVAL_);
        uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
        if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len)) return Sys::fail(d::EFAULT_);
        const auto* p = static_cast<const uint8_t*>(h.iov[i].iov_base);
        flat.insert(flat.end(), p, p + h.iov[i].iov_len);
      }
      return net_ctl_write(fd, flat.data(), flat.size());
    }
    if (h.control && h.control_len) {
      if (int e = control_to_host(h.control, h.control_len, control)) return Sys::fail(e);
      msg.msg_control = control.empty() ? nullptr : control.data();
      msg.msg_controllen = control.size();
    }
    bool dgram = local_dgram(fd);
    int sflags = flags | MSG_NOSIGNAL | (is_inert_ctl(fd) || dgram ? MSG_DONTWAIT : 0);
    size_t size = 0;
    for (int32_t i = 0; i < h.count; ++i) size += h.iov[i].iov_len;
    long r = sendmsg(fd, &msg, sflags);
    if (r < 0 && !h.name && net_lo_reconnect(fd)) r = sendmsg(fd, &msg, sflags);
    return guest_send_result(fd, guest_flags, peer, dgram, r, size);
  }
  uint32_t control_room = h.control ? h.control_len : 0;
  if (control_room) {
    if (!vm::range_in_guest(h.control, control_room)) return Sys::fail(d::EFAULT_);
    uint32_t fds = std::min(kMaxPassedFds, control_room / 4);
    control.assign(CMSG_SPACE(fds * sizeof(int)), 0);
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (h.iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(h.iov[i].iov_base), h.iov[i].iov_len))
        prepared = true;
    }
    if (prepared) r = recvmsg(fd, &msg, flags);
  }
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  bool truncated = false;
  h.control_len = control_room ? control_to_guest(msg, gp<uint8_t>(h.control), control_room, &truncated) : 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u) |
            (truncated ? 0x20u : 0u);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (fd >= 0) set_inert_ctl(fd, false);
    if (fd >= 0 && type == SOCK_STREAM) {
      socket_flags::update(fd, socket_flags::Unconnected, true);
      kevent::socket_waiting(fd);
    }
    return host(fd);
  }
  // Local sockets: their addresses are paths under the root (Address).
  if (domain == 1) {
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET)
      return Sys::fail(d::err(EPROTOTYPE));
    if (protocol) return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(AF_UNIX, type, 0);
    if (fd >= 0) set_inert_ctl(fd, false);
    if (fd >= 0 && type != SOCK_DGRAM) {
      socket_flags::update(fd, socket_flags::Unconnected, true);
      kevent::socket_waiting(fd);
    }
    return host(fd);
  }
  if (domain == 17) return open_route_socket(type);  // Darwin PF_ROUTE
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) {
    if (wifi::enabled()) {
      int fd = wifi::open_kev_socket();
      if (fd >= 0) {
        set_inert_ctl(fd, false);
        return Sys::ok(fd);
      }
    }
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    set_inert_ctl(pair[0], true);
    ctl_register(pair[0], keep);
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d (%s)", domain, type, protocol, g_exe_path);
  return Sys::fail(d::EAFNOSUPPORT_);
}


// XNU allows a wildcard v6 listener after a v4 one, but a dual-stack
// listener already bound to :: owns the v4 port too. On Linux REUSEADDR can
// defer the conflict until listen(), when V6ONLY can no longer be changed.
Sys bind_socket(int fd, Address& addr) {
  int type = 0, only = 0, reuse = 0, share = 0;
  socklen_t len = sizeof(int);
  if (addr.storage.ss_family != AF_INET6 ||
      !IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<const sockaddr_in6*>(addr.ptr())->sin6_addr) ||
      getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) || type != SOCK_STREAM ||
      getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &only, &len) || only ||
      getsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, &len) ||
      getsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &share, &len) || share)
    return host(bind(fd, addr.ptr(), addr.len));

  const int off = 0, on = 1;
  if (reuse && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &off, sizeof off))
    return Sys::fail(d::err(errno));
  if (bind(fd, addr.ptr(), addr.len) == 0) {
    if (reuse && socket_flags::update(fd, socket_flags::PendingReuse, true) < 0)
      setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    return Sys::ok();
  }
  const int error = errno;
  if (error == EADDRINUSE && !setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on)) {
    if (!bind(fd, addr.ptr(), addr.len)) {
      if (reuse) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
      socket_flags::update(fd, socket_flags::GuestDualStack, true);
      return Sys::ok();
    }
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
  }
  if (reuse) {
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    // A v6 TIME_WAIT socket also collides with the non-reuse bind.
    if (error == EADDRINUSE) return host(bind(fd, addr.ptr(), addr.len));
  }
  return Sys::fail(d::err(error));
}

// Only the VM's boot mode can opt in to LAN listeners. In bridged mode the
// guest's bind address already determines which interfaces can reach it.
const bool kBridged = [] {
  const char* mode = getenv("IDROID_BRIDGED");
  return mode && !strcmp(mode, "1");
}();

Sys listen_socket(int fd, int backlog) {
  int domain = 0;
  socklen_t len = sizeof domain;
  getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len);
  if (!kBridged && (domain == AF_INET || domain == AF_INET6) && setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) != 0)
    ILOG(kMissing, "listen fd %d: not bound to the loopback interface (%s)", fd, strerror(errno));
  if (domain == AF_INET6) {
    const int flags = socket_flags::get(fd);
    if (flags >= 0 && (flags & socket_flags::PendingReuse)) {
      const int on = 1;
      if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on)) return Sys::fail(d::err(errno));
      socket_flags::update(fd, socket_flags::PendingReuse, false);
    }
  }
  return host(listen(fd, backlog));
}

// (fd, sockaddr* peer, socklen_t* len)
Sys accept_socket(int fd, uint64_t dst, uint64_t len) {
  if (dst && (!vm::range_in_guest(len, 4) || !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kAddressMax))))
    return Sys::fail(d::EFAULT_);
  Address peer;
  int conn = accept(fd, peer.ptr(), &peer.len);
  if (conn < 0) return Sys::fail(d::err(errno));
  if ((!kBridged || wifi::offline()) && !loopback(peer.storage)) {
    // The device can also reach its own LAN address through loopback.
    char dev[16] = {};
    socklen_t dev_len = sizeof dev;
    if (getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &dev_len) || strcmp(dev, "lo")) {
      close(conn);
      return Sys::fail(d::err(ECONNABORTED));
    }
  }
  set_inert_ctl(conn, false);
  // Darwin's new socket has the listener's O_NONBLOCK; Linux's starts without.
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
  // The option is inherited even if the peer has closed before accept.
  if (nosigpipe::get(fd) == 1) socket_flags::update(conn, socket_flags::NoPipe, true);
  // XNU leaves V6ONLY on the listener, even when the caller explicitly set it.
  if (peer.storage.ss_family == AF_INET6)
    socket_flags::update(conn, socket_flags::GuestDualStack, true);
  if (dst) peer.write(gp<void>(dst), gp<uint32_t>(len));
  return Sys::ok(static_cast<uint64_t>(conn));
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) {
    socket_flags::update(fd, socket_flags::Unconnected, false);
    kevent::socket_connecting(fd);
  } else {
    kevent::socket_ready(fd);
  }
  return result;
}

// Linux's struct tcp_info (include/uapi/linux/tcp.h), as far as TCP_CONNECTION_INFO reads it:
// glibc's <netinet/tcp.h> stops short of the later fields, and <linux/tcp.h> cannot be
// included beside it. A kernel older than a field leaves it zero.
struct LinuxTcpInfo {
  uint8_t state, ca_state, retransmits, probes, backoff, options, wscale, app_limited;
  uint32_t rto, ato, snd_mss, rcv_mss, unacked, sacked, lost, retrans, fackets;
  uint32_t last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
  uint32_t pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd, advmss, reordering;
  uint32_t rcv_rtt, rcv_space, total_retrans;
  uint64_t pacing_rate, max_pacing_rate, bytes_acked, bytes_received;
  uint32_t segs_out, segs_in, notsent_bytes, min_rtt, data_segs_in, data_segs_out;
  uint64_t delivery_rate, busy_time, rwnd_limited, sndbuf_limited;
  uint32_t delivered, delivered_ce;
  uint64_t bytes_sent, bytes_retrans;
  uint32_t dsack_dups, reord_seen, rcv_ooopack, snd_wnd, rcv_wnd;
};
static_assert(offsetof(LinuxTcpInfo, bytes_sent) == 200 && sizeof(LinuxTcpInfo) == 240);

// Darwin's struct tcp_connection_info (<netinet/tcp.h> of the iOS SDK), 112 bytes.
struct DarwinTcpConnectionInfo {
  uint8_t state, snd_wscale, rcv_wscale, pad;
  uint32_t options, flags, rto, maxseg, snd_ssthresh, snd_cwnd, snd_wnd, snd_sbbytes, rcv_wnd;
  uint32_t rttcur, srtt, rttvar, tfo;
  uint64_t txpackets, txbytes, txretransmitbytes, rxpackets, rxbytes, rxoutoforderbytes;
  uint64_t txretransmitpackets;
};
static_assert(sizeof(DarwinTcpConnectionInfo) == 112);

// TCP_CONNECTION_INFO from Linux's TCP_INFO: the state as Darwin numbers it (TSI_S_*), sizes
// in bytes where Linux counts segments, times in milliseconds where it has microseconds.
Sys tcp_connection_info(int fd, uint64_t dst, uint64_t len_addr) {
  if (!vm::range_in_guest(len_addr, sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(len_addr);
  LinuxTcpInfo t{};
  socklen_t tlen = sizeof t;
  if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &t, &tlen) < 0) return Sys::fail(d::err(errno));
  // Linux: ESTABLISHED 1, SYN_SENT, SYN_RECV, FIN_WAIT1, FIN_WAIT2, TIME_WAIT, CLOSE,
  // CLOSE_WAIT, LAST_ACK, LISTEN, CLOSING 11.
  static constexpr uint8_t kState[] = {0, 4, 2, 3, 6, 9, 10, 0, 5, 8, 1, 7};
  auto bytes = [&](uint64_t segments) {
    return static_cast<uint32_t>(std::min<uint64_t>(segments * t.snd_mss, UINT32_MAX));
  };
  int queued = 0;
  ioctl(fd, TIOCOUTQ, &queued);
  DarwinTcpConnectionInfo c{};
  c.state = t.state < sizeof kState ? kState[t.state] : 0;
  c.snd_wscale = t.wscale & 0xf;
  c.rcv_wscale = t.wscale >> 4;
  c.options = t.options & 0xf;  // timestamps, SACK, window scaling, ECN: the same bits
  c.rto = t.rto / 1000;
  c.maxseg = t.snd_mss;
  c.snd_ssthresh = bytes(t.snd_ssthresh);
  c.snd_cwnd = bytes(t.snd_cwnd);
  c.snd_wnd = t.snd_wnd;
  c.snd_sbbytes = static_cast<uint32_t>(std::max(queued, 0));
  c.rcv_wnd = t.rcv_wnd ? t.rcv_wnd : t.rcv_space;
  c.rttcur = c.srtt = t.rtt / 1000;
  c.rttvar = t.rttvar / 1000;
  c.txpackets = t.segs_out;
  c.txbytes = t.bytes_sent;
  c.txretransmitbytes = t.bytes_retrans;
  c.rxpackets = t.segs_in;
  c.rxbytes = t.bytes_received;
  c.txretransmitpackets = t.total_retrans;
  // As much as fits, as XNU's sooptcopyout copies.
  uint32_t n = std::min<uint32_t>(*len, sizeof c);
  if (n && !vm::range_in_guest(dst, n)) return Sys::fail(d::EFAULT_);
  memcpy(gp<void>(dst), &c, n);
  *len = n;
  return Sys::ok();
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) < 0) {
    if (errno == EBADF) return Sys::fail(d::EBADF_);
    // Non-socket descriptors (e.g. eventfd for PF_SYSTEM): advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  // Local (AF_UNIX) peer PID: Darwin SOL_LOCAL (0), LOCAL_PEERPID (2) returns the peer's
  // guest PID translated from Linux SO_PEERCRED.
  if (domain == AF_UNIX && get && level == 0 && opt == 2) {
    if (!a[3] || !a[4] || !vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
    uint32_t cap = *gp<uint32_t>(a[4]);
    if (cap < sizeof(int32_t)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(int32_t))) return Sys::fail(d::EFAULT_);
    ucred peer{};
    socklen_t peer_len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) < 0) return Sys::fail(d::err(errno));
    int32_t gpid = peer.pid > 0 ? proc::guest_pid_of(peer.pid) : -1;
    if (gpid <= 0) return Sys::fail(d::ESRCH_);
    *gp<int32_t>(a[3]) = gpid;
    *gp<uint32_t>(a[4]) = sizeof gpid;
    return Sys::ok();
  }
  // A private loopback socket (lo_convert) has its socket-level options, time limits included.
  // SO_NOSIGPIPE is every socket's.
  if (domain != AF_INET && domain != AF_INET6 && !(level == 0xffff && opt == 0x1022) &&
      !(domain == AF_UNIX && level == 0xffff && lo_bound_port(fd) >= 0)) {
    // Local socket pairs and inert control sockets have advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  bool quiet = false;  // SO_NOSIGPIPE
  bool policy = false;  // advisory Darwin options: set is accepted, get answers 0
  bool is_timeval = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; is_timeval = true; break;
      case 0x1006: opt = SO_RCVTIMEO; is_timeval = true; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1022:
        // SO_NOSIGPIPE and F_SETNOSIGPIPE share one flag for writes and sends.
        if (!get) {
          if (a[4] < sizeof(int)) return Sys::fail(d::EINVAL_);
          if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
          return host(nosigpipe::set(fd, *gp<int>(a[3]) != 0));
        }
        quiet = true;
        break;
      // SO_RESTRICTIONS (interfaces a socket may not use) and SO_OPPORTUNISTIC (traffic
      // that yields to others): Darwin's network policy, which the one interface here has
      // nothing to apply to. lockdownd closes its listener where SO_RESTRICTIONS fails.
      case 0x1081: case 0x1102:
      // SO_RANDOMPORT, SO_NET_SERVICE_TYPE and SO_NETSVC_MARKING_LEVEL: how the traffic is
      // classed, which this one interface does not mark (a new connection's is 0, best effort).
      case 0x1082: case 0x1116: case 0x1119:
      // More of them, private: which interfaces and radios it may use or wake, what its
      // statistics are filed under.
      case 0x1126: case 0x1137: case 0x10000: case 0x20000:
        if (!get) return Sys::ok();
        policy = true;
        break;
      // SO_TRAFFIC_CLASS: 100 to 900 by hundreds, 0 best effort, 1 background. Network.framework
      // gives a connection up where a class it was asked for is refused.
      case 0x1086: {
        if (get) {
          policy = true;
          break;
        }
        if (a[4] < sizeof(int)) return Sys::fail(d::EINVAL_);
        if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
        const int tc = *gp<int>(a[3]);
        if (tc != 1 && (tc < 0 || tc > 900 || tc % 100)) return Sys::fail(d::EINVAL_);
        return Sys::ok();
      }
      // SO_NREAD (for a datagram socket, the first datagram's size, as Linux's FIONREAD
      // gives it) and SO_NWRITE: read only.
      case 0x1020: case 0x1024: {
        if (!get) return Sys::fail(d::ENOPROTOOPT_);
        int value = 0;
        if (ioctl(fd, opt == 0x1020 ? FIONREAD : TIOCOUTQ, &value) < 0) return Sys::fail(d::err(errno));
        if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
        if (*gp<socklen_t>(a[4]) < sizeof value) return Sys::fail(d::EINVAL_);
        if (!vm::range_in_guest(a[3], sizeof value)) return Sys::fail(d::EFAULT_);
        *gp<int>(a[3]) = value;
        *gp<socklen_t>(a[4]) = sizeof value;
        return Sys::ok();
      }
      default:
        ILOG(kMissing, "%ssockopt SOL_SOCKET 0x%x (%s)", get ? "get" : "set", opt, g_exe_path);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP && opt == 3) {
    opt = IP_TOS;
  } else if (level == IPPROTO_IP && opt == 28 && !get) {  // IP_DONTFRAG
    if (a[4] < sizeof(int)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    const int pmtu = *gp<int>(a[3]) ? IP_PMTUDISC_DO : IP_PMTUDISC_WANT;
    return host(setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &pmtu, sizeof pmtu));
  } else if (level == IPPROTO_TCP) {
    // TCP's options are a TCP socket's alone.
    int type = 0;
    socklen_t type_len = sizeof type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len) < 0 || type != SOCK_STREAM)
      return Sys::fail(d::EINVAL_);
    switch (opt) {
      case 1: opt = TCP_NODELAY; break;
      case 0x10: opt = TCP_KEEPIDLE; break;  // TCP_KEEPALIVE, seconds
      case 0x101: opt = TCP_KEEPINTVL; break;
      case 0x102: opt = TCP_KEEPCNT; break;
      case 0x201: opt = TCP_NOTSENT_LOWAT; break;
      case 0x106:  // TCP_CONNECTION_INFO
        if (!get) return Sys::fail(d::ENOPROTOOPT_);
        return tcp_connection_info(fd, a[3], a[4]);
      // TCP_CONNECTIONTIMEOUT, TCP_RXT_CONNDROPTIME, TCP_RXT_FINDROP, TCP_SENDMOREACKS,
      // TCP_ENABLE_ECN, TCP_FASTOPEN: taken; Linux's own timers and defaults apply.
      case 0x20: case 0x80: case 0x100: case 0x103: case 0x104: case 0x105:
        if (!get) return Sys::ok();
        policy = true;
        break;
      default:
        ILOG(kMissing, "%ssockopt IPPROTO_TCP 0x%x (%s)", get ? "get" : "set", opt, g_exe_path);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IPV6 && opt == 27) {
    opt = IPV6_V6ONLY;
  } else if (!out_if) {
    ILOG(kMissing, "%ssockopt level %d 0x%x (%s)", get ? "get" : "set", level, opt, g_exe_path);
    return Sys::fail(d::ENOPROTOOPT_);
  }
  // Darwin arm64 struct timeval has 32-bit tv_usec + 4-byte padding; Linux uses 64-bit tv_usec.
  struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
  static_assert(sizeof(DarwinTimeval) == 16);
  if (is_timeval) {
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv;
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      timeval ltv{dtv.sec, dtv.usec};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{ltv.tv_sec, static_cast<int32_t>(ltv.tv_usec), 0};
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    *len = sizeof dtv;
    return Sys::ok();
  }
  const bool reuse6 = domain == AF_INET6 && level == SOL_SOCKET && opt == SO_REUSEADDR;
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    auto result = host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
    if (!result.err && reuse6) socket_flags::update(fd, socket_flags::PendingReuse, false);
    return result;
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  const bool v6only = domain == AF_INET6 && level == IPPROTO_IPV6 && opt == IPV6_V6ONLY;
  const int markers = reuse6 || v6only ? socket_flags::get(fd) : 0;
  const bool deferred = reuse6 && markers > 0 && (markers & socket_flags::PendingReuse);
  if (v6only && markers > 0 && (markers & socket_flags::GuestDualStack)) policy = true;
  if (out_if || quiet || policy || deferred || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    *len = sizeof value;
    if (deferred) {
      value = 1;
    } else if (quiet) {
      value = nosigpipe::get(fd);
      if (value < 0) return Sys::fail(d::err(errno));
    } else if (policy) {
      value = 0;
    } else if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), len));
}

// The process's NECP descriptors. Like XNU's necp_fd_data (bsd/net/necp_client.c),
// each open description owns its clients and flows. Its eventfd stays readable
// as long as any client has an unread result.
struct NecpClient {
  uint8_t id[16];
  bool read;
  bool local;
  bool listener;
};

// Darwin NECP_CLIENT_PARAMETER_* (bsd/net/necp.h), also used by iDroid
// #5415. Remember the route requirements rather than keeping guest pointers.
// The address TLVs have a prefix byte before the Darwin sockaddr.
void read_route_params(NecpClient& client, std::span<const uint8_t> bytes) {
  while (bytes.size() >= 5) {
    const auto type = bytes.front();
    uint32_t size;
    memcpy(&size, bytes.data() + 1, sizeof size);
    bytes = bytes.subspan(5);
    if (size > bytes.size()) return;
    auto value = bytes.first(size);
    bytes = bytes.subspan(size);
    if (type == 250 && size == 4) {
      client.listener |= (value.front() & 8) != 0;
    } else if (type == 9 && size >= 4 && !memcmp(value.data(), "lo0", 4)) {
      client.local = true;
    } else if ((type == 12 || type == 13) && size >= 3) {
      auto addr = value.subspan(1);
      if (addr[0] > addr.size()) continue;
      if (addr[1] == 2 && addr[0] >= 16) {
        client.local |= addr[4] == 127;
      } else if (addr[1] == 30 && addr[0] >= 28) {
        in6_addr ip{};
        memcpy(&ip, addr.data() + 8, sizeof ip);
        client.local |= IN6_IS_ADDR_LOOPBACK(&ip) ||
                        (IN6_IS_ADDR_V4MAPPED(&ip) && ip.s6_addr[12] == 127);
      }
    }
  }
}

struct NecpFlow {
  uint8_t id[16], client[16];
};
// A duplicate can survive fork. Share the results and the eventfd counter's
// state across that fork, but keep descriptor numbers and flags process-local.
// An anonymous shared mapping is reclaimed with the last process mapping it.
// Only the pages actually used by these bounded tables are touched.
struct NecpState {
  shm::Lock lock;
  std::atomic<size_t> nclients{0};  // also sampled to decide whether to watch
  size_t nflows = 0;
  bool signalled = false;
  bool up = false;
  NecpClient client[4096];
  NecpFlow flow[16384];
  std::span<NecpClient> clients() { return {client, nclients.load()}; }
  std::span<NecpFlow> flows() { return {flow, nflows}; }

  NecpClient* find(const uint8_t* id) {
    for (const auto& f : flows())
      if (!memcmp(f.id, id, 16)) { id = f.client; break; }
    for (auto& c : clients())
      if (!memcmp(c.id, id, 16)) return &c;
    return nullptr;
  }

  void sync(int fd) {
    auto all = clients();
    bool unread = std::any_of(all.begin(), all.end(), [](const auto& c) { return !c.read; });
    if (unread == signalled) return;
    uint64_t count = 1;
    ssize_t n;
    do {
      n = unread ? write(fd, &count, sizeof count) : read(fd, &count, sizeof count);
    } while (n < 0 && errno == EINTR);
    if (n == sizeof count || (n < 0 && errno == EAGAIN)) signalled = unread;
  }
};
struct NecpDescriptor {
  struct Fd {
    int number;
    bool clofork;
    bool fileport = false;
    bool operator==(int fd) const { return number == fd; }
  };
  struct Unmap {
    void operator()(NecpState* state) const { munmap(state, sizeof *state); }
  };
  std::vector<Fd> fds;
  std::unique_ptr<NecpState, Unmap> state;
};
std::mutex g_necp_lock;
std::vector<NecpDescriptor> g_necp;
std::atomic<bool> g_has_necp{false};
int g_route_source = -1;

NecpDescriptor* necp_descriptor(int fd) {
  for (auto& desc : g_necp)
    if (std::find(desc.fds.begin(), desc.fds.end(), fd) != desc.fds.end()) return &desc;
  return nullptr;
}

// NetworkLink atomically renames network-v4 into place, including when
// Android loses its default network. Watch the containing directory, not
// the replaced inode. The kevent timer thread also samples the route in
// case the panel is absent or has stopped publishing.
void start_route_watch() {
  if (g_route_source >= 0) return;
  std::string home = std::string(path::root()) + "/..";
  int fd = -1;
  if (access((home + "/network-v4").c_str(), F_OK) == 0) {
    fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd >= 0 && inotify_add_watch(fd, home.c_str(), IN_MOVED_TO | IN_DELETE) < 0) {
      close(fd);
      fd = -1;
    }
  }
  if (kevent::watch_network(fd)) g_route_source = fd;
  else {
    if (fd >= 0) close(fd);
    ILOG(kMissing, "necp: cannot watch network changes");
  }
}

bool have_clients() {
  return std::any_of(g_necp.begin(), g_necp.end(), [](const auto& d) { return d.state->nclients != 0; });
}

void stop_unused_route_watch() {
  if (g_route_source < 0 || have_clients()) return;
  close(g_route_source);
  g_route_source = -1;
}

void refresh_route() {
  bool up = net_ipv4_route();
  for (auto& desc : g_necp) {
    auto& state = *desc.state;
    shm::Hold hold(state.lock);
    if (up == state.up) continue;
    state.up = up;
    for (auto& c : state.clients()) c.read = false;
    state.sync(desc.fds.front().number);
  }
}

Sys necp_open() {
  std::lock_guard<std::mutex> lock(g_necp_lock);
  int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (fd < 0) return host(fd);
  void* p = mmap(nullptr, sizeof(NecpState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    int error = errno;
    close(fd);
    return Sys::fail(d::err(error));
  }
  auto& desc = g_necp.emplace_back();
  desc.state.reset(new (p) NecpState);
  desc.fds.push_back({fd, true});
  g_has_necp = true;
  return Sys::ok(static_cast<uint64_t>(fd));
}

// The network agent that says en0 has a DNS server, as configd registers one with XNU: without
// it Network.framework takes a network with a route for one without DNS (nw_path_has_dns).
constexpr uint8_t kDnsAgent[16] = {0x63, 0x61, 0x72, 0x72, 0x79, 0x73, 0x44, 0x4e,
                                   0x93, 0x41, 0x67, 0x65, 0x6e, 0x74, 0x00, 0x01};
// Its data: the resolver configd has too, idroid-dns's.
constexpr char kDnsAgentData[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
    "<plist version=\"1.0\"><dict><key>Class</key><integer>0</integer><key>Protocol</key><integer>0</integer>"
    "<key>InterfaceName</key><string>en0</string>"
    "<key>NameServers</key><array><string>127.0.0.1</string></array></dict></plist>";
// struct netagent (XNU bsd/net/network_agent.h), its data after it.
struct NetAgent {
  uint8_t uuid[16];
  char domain[32], type[32], description[128];
  uint32_t flags, data_size;
};
static_assert(sizeof(NetAgent) == 216);

// A client's result in XNU's order (necp_update_client_result): its flags, its id, the
// policy result, then, with a route, the interface it routes through, the effective MTU, the
// interface's network agent and that interface again, as its generation and index. TLVs have
// a one-byte type and a 32-bit length.
size_t necp_result(const NecpClient& client, bool up, uint8_t* out) {
  size_t n = 0;
  auto put = [&](uint8_t type, const void* value, uint32_t length) {
    out[n] = type;
    memcpy(out + n + 1, &length, 4);
    memcpy(out + n + 5, value, length);
    n += 5 + length;
  };
  auto put32 = [&](uint8_t type, uint32_t value) { put(type, &value, 4); };
  // Only a routed, external path gets en0 and its DNS agent. Loopback
  // remains satisfied even when the VM has lost its default route.
  uint32_t flags = up ? 0x100024u : 0u;  // global Internet, IPv4, satisfied
  if (client.local) flags = 0x23u;
  else if (client.listener && !up) flags = 0x20u;
  put32(7, flags);
  put(1, client.id, 16);             // CLIENT_ID
  put32(2, 1);                // POLICY_RESULT: pass
  if (client.local) {
    const uint32_t lo[2] = {1, 1};  // generation, lo0 index
    put32(5, lo[1]);
    put(8, lo, sizeof lo);
  } else if (up) {
    put32(5, kInterfaceIndex);  // INTERFACE_INDEX
    put32(10, 1500);            // EFFECTIVE_MTU
    uint8_t agent[20] = {1};    // NETAGENT: generation, uuid
    memcpy(agent + 4, kDnsAgent, sizeof kDnsAgent);
    put(6, agent, sizeof agent);
    const uint32_t iface[2] = {1, kInterfaceIndex};  // INTERFACE: generation, index
    put(8, iface, sizeof iface);
  }
  return n;
}
constexpr size_t kNecpResultMax = 3 * 5 + 16 + 4 + 4 + 4 * 5 + 4 + 4 + 20 + 8;

Sys necp_action(const uint64_t* a) {
  const int fd = static_cast<int>(a[0]);
  std::lock_guard<std::mutex> lock(g_necp_lock);
  auto* owner = necp_descriptor(fd);
  if (!owner) return Sys::fail(fcntl(fd, F_GETFD) < 0 ? d::EBADF_ : d::err(ENODEV));
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 8) {  // COPY_AGENT
    if (!a[2] || a[3] != sizeof kDnsAgent || !a[4] || !size) return Sys::fail(d::EINVAL_);
    if (memcmp(id, kDnsAgent, sizeof kDnsAgent)) return Sys::fail(d::ENOENT_);
    NetAgent agent{};
    constexpr size_t data_size = sizeof kDnsAgentData - 1;
    if (size < sizeof agent + data_size) return Sys::fail(d::EINVAL_);
    memcpy(agent.uuid, kDnsAgent, sizeof kDnsAgent);
    strcpy(agent.domain, "SystemConfig");
    strcpy(agent.type, "DNSAgent");
    strcpy(agent.description, "DNS Agent");
    agent.flags = 3;  // REGISTERED | ACTIVE
    agent.data_size = data_size;
    memcpy(buf, &agent, sizeof agent);
    memcpy(buf + sizeof agent, kDnsAgentData, data_size);
    return Sys::ok();
  }
  if (a[1] == 9) {  // COPY_INTERFACE
    // struct necp_interface_details (XNU bsd/net/necp.h): the name is IFXNAMSIZ (24) bytes.
    // type is the functional type (IFRTYPE_FUNCTIONAL_*: 1 loopback, 3 Wi-Fi).
    struct Interface {
      char name[24];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    static_assert(sizeof(Interface) == 48);
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    memcpy(&req_index, id, sizeof req_index);
    Interface iface{};
    if (req_index == kInterfaceIndex) iface = {"en0", kInterfaceIndex, 1, 3, 0, 0x1400, 1500};
    else if (req_index == 1) iface = {"lo0", 1, 1, 1, 0, 0, 16384};
    else return Sys::fail(d::ENOENT_);
    memset(buf, 0, size);
    memcpy(buf, &iface, sizeof iface);
    return Sys::ok();
  }
  const uint64_t action = a[1];
  const bool copy = action == 4 || action == 16 || action == 26;
  static constexpr uint8_t wildcard[16]{};
  // A copy without an id is the wildcard; one with an id of another length is ERANGE.
  if (copy && a[2] && a[3] != 16) return Sys::fail(d::ERANGE_);
  if (!copy && a[3] != 16) return Sys::fail(d::EINVAL_);
  const uint8_t* want = a[2] ? id : wildcard;

  auto& state = *owner->state;
  if (action == 1) {
    if (!size) return Sys::fail(d::EINVAL_);
    start_route_watch();  // subscribe before sampling
    refresh_route();
  } else if (copy && (action == 4 || g_route_source < 0)) {
    refresh_route();
  }
  shm::Hold hold(state.lock);
  auto clients = state.clients();
  auto flows = state.flows();
  Sys result = Sys::ok();
  switch (action) {
    case 1: {  // ADD
      if (clients.size() == std::size(state.client)) return Sys::fail(d::ENOMEM_);
      NecpClient c{};
      read_route_params(c, {buf, size});
      if (!fill_random(c.id, 16)) return Sys::fail(d::EIO_);
      c.id[9] &= ~1;
      memcpy(id, c.id, 16);
      state.client[clients.size()] = c;
      state.nclients = clients.size() + 1;
      break;
    }
    case 2:  // REMOVE
      state.nflows = std::remove_if(flows.begin(), flows.end(),
          [&](const auto& f) { return !memcmp(f.client, id, 16); }) - flows.begin();
      state.nclients = std::remove_if(clients.begin(), clients.end(),
          [&](const auto& c) { return !memcmp(c.id, id, 16); }) - clients.begin();
      stop_unused_route_watch();
      break;
    case 18:  // REMOVE_FLOW
      state.nflows = std::remove_if(flows.begin(), flows.end(),
          [&](const auto& f) { return !memcmp(f.id, id, 16); }) - flows.begin();
      break;
    case 4: case 16: case 26: {  // COPY_RESULT, COPY_UPDATED_RESULT(_FINAL)
      if (!size || !a[4]) return Sys::fail(d::EINVAL_);
      NecpClient* c = nullptr;
      if (!memcmp(want, wildcard, 16)) {
        for (auto& x : clients)
          if (!x.read) { c = &x; break; }
      } else {
        c = state.find(want);
      }
      if (!c) return Sys::fail(d::ENOENT_);
      if (action != 4 && c->read) return Sys::ok();  // nothing new
      uint8_t out[kNecpResultMax];
      size_t n = necp_result(*c, state.up, out);
      if (size < n) {
        if (action == 26) c->read = true;
        state.sync(fd);
        return Sys::fail(d::EINVAL_);
      }
      memcpy(buf, out, n);
      c->read = true;
      result = Sys::ok(n);
      break;
    }
    case 17: {  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      auto* client = state.find(id);
      if (!client) return Sys::fail(d::ENOENT_);
      if (flows.size() == std::size(state.flow)) return Sys::fail(d::ENOMEM_);
      if (!fill_random(buf + 16, 16)) return Sys::fail(d::EIO_);
      buf[25] |= 1;  // a flow's id
      NecpFlow f{};
      memcpy(f.id, buf + 16, 16);
      memcpy(f.client, client->id, 16);
      state.flow[state.nflows++] = f;
      break;
    }
    default: return Sys::fail(d::ENOTSUP_);
  }
  state.sync(fd);
  return result;
}

// The DNS servers to ask: the app's published ones, then /etc/resolv.conf's.
struct Nameserver {
  sockaddr_storage addr{};
  socklen_t len = 0;
  int family = AF_UNSPEC;
};
int dns_servers(Nameserver (&servers)[4]) {
  int nservers = 0;
  auto add_server = [&](const char* ip_in) {
    if (nservers >= 4) return;
    char ip[96];
    snprintf(ip, sizeof ip, "%s", ip_in);
    in_addr v4{};
    if (inet_pton(AF_INET, ip, &v4) == 1) {
      auto* sa = reinterpret_cast<sockaddr_in*>(&servers[nservers].addr);
      sa->sin_family = AF_INET;
      sa->sin_port = htons(53);
      sa->sin_addr = v4;
      servers[nservers].len = sizeof(sockaddr_in);
      servers[nservers].family = AF_INET;
      ++nservers;
      return;
    }
    uint32_t scope = 0;
    if (char* pct = strchr(ip, '%')) {
      *pct = 0;
      scope = if_nametoindex(pct + 1);
      if (!scope) return;
    }
    in6_addr v6{};
    if (inet_pton(AF_INET6, ip, &v6) == 1) {
      auto* sa6 = reinterpret_cast<sockaddr_in6*>(&servers[nservers].addr);
      sa6->sin6_family = AF_INET6;
      sa6->sin6_port = htons(53);
      sa6->sin6_addr = v6;
      sa6->sin6_scope_id = scope;
      servers[nservers].len = sizeof(sockaddr_in6);
      servers[nservers].family = AF_INET6;
      ++nservers;
    }
  };
  if (FILE* f = fopen("/etc/resolv.conf", "r")) {
    char line[256];
    while (nservers < 4 && fgets(line, sizeof line, f)) {
      char ip[96];
      if (sscanf(line, " nameserver %95s", ip) != 1) continue;
      add_server(ip);
    }
    fclose(f);
  }
  return nservers;
}

// A query for the name's records of a type (RFC 1035), in a packet of 512 bytes. Its length, 0 for
// a name that is none, -1 where it cannot be made.
int dns_question(const char* host, uint8_t type, uint8_t* pkt) {
  uint16_t txid = 0;
  if (!fill_random(reinterpret_cast<uint8_t*>(&txid), sizeof txid)) return -1;
  memset(pkt, 0, 12);
  pkt[0] = static_cast<uint8_t>(txid >> 8);
  pkt[1] = static_cast<uint8_t>(txid & 0xff);
  pkt[2] = 0x01;  // RD = 1
  pkt[5] = 0x01;  // QDCOUNT = 1
  size_t qlen = 12;
  const char* p = host;
  while (*p) {
    const char* dot = strchr(p, '.');
    size_t l = dot ? static_cast<size_t>(dot - p) : strlen(p);
    if (l == 0) { if (!dot) break; p = dot + 1; continue; }
    if (l > 63 || qlen + 1 + l + 5 > 512) return 0;
    pkt[qlen++] = static_cast<uint8_t>(l);
    memcpy(pkt + qlen, p, l);
    qlen += l;
    if (!dot) break;
    p = dot + 1;
  }
  pkt[qlen++] = 0;
  pkt[qlen++] = 0; pkt[qlen++] = type;
  pkt[qlen++] = 0; pkt[qlen++] = 1;  // QCLASS = IN
  return static_cast<int>(qlen);
}

// Minimal RFC 1035 IPv4 A-record resolver against /etc/resolv.conf (static glibc
// has no NSS). False where no server answered, which is not the same as a name without addresses:
// iOS remembers the latter for a minute.
bool resolve4_linux_dns(const char* name, size_t name_len, uint8_t* out, size_t cap, size_t* len) {
  // A fully qualified name can have a final dot after its 253 characters.
  if (name_len && name[name_len - 1] == '.') --name_len;
  if (cap < 4 || name_len == 0 || name_len > 253) return true;
  char host[256];
  memcpy(host, name, name_len);
  host[name_len] = 0;
  in_addr literal{};
  if (inet_pton(AF_INET, host, &literal) == 1) {
    memcpy(out, &literal, 4);
    *len = 4;
    return true;
  }

  Nameserver servers[4];
  int nservers = dns_servers(servers);
  if (nservers == 0) return false;

  uint8_t pkt[512];
  const int made = dns_question(host, 1 /* A */, pkt);
  if (made <= 0) return made == 0;
  const size_t qlen = static_cast<size_t>(made);

  auto skip_name = [](const uint8_t* buf, size_t blen, size_t off) -> size_t {
    for (int hops = 0; hops < 64 && off < blen; ++hops) {
      uint8_t b = buf[off];
      if (b == 0) return off + 1;
      if ((b & 0xc0) == 0xc0) return (off + 2 <= blen) ? off + 2 : blen + 1;
      off += 1 + b;
    }
    return blen + 1;
  };

  auto question_matches = [&](const uint8_t* resp, size_t rlen) -> bool {
    if (rlen < qlen) return false;
    // Compare QNAME labels case-insensitively and QTYPE/QCLASS exactly.
    size_t off = 12;
    while (off < qlen - 4) {
      uint8_t lbl = pkt[off];
      if (resp[off] != lbl) return false;
      ++off;
      if (lbl == 0) break;
      if (off + lbl > qlen - 4) return false;
      for (uint8_t k = 0; k < lbl; ++k) {
        if (tolower(static_cast<unsigned char>(resp[off + k])) !=
            tolower(static_cast<unsigned char>(pkt[off + k])))
          return false;
      }
      off += lbl;
    }
    return off == qlen - 4 && memcmp(resp + off, pkt + off, 4) == 0;
  };

  // Each server in turn, three times: a packet can be lost.
  bool answered = false;
  for (int ask = 0; ask < 3 * nservers && !answered; ++ask) {
    const int s = ask % nservers;
    int fd = socket(servers[s].family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) continue;
    timeval tv{ask < nservers ? 1 : 3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    uint8_t resp[512];
    ssize_t r = -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&servers[s].addr), servers[s].len) == 0 &&
        send(fd, pkt, qlen, MSG_NOSIGNAL) == static_cast<ssize_t>(qlen)) {
      r = recv(fd, resp, sizeof resp, 0);
    }
    close(fd);
    if (r < 12) continue;
    size_t rlen = static_cast<size_t>(r);
    if (resp[0] != pkt[0] || resp[1] != pkt[1]) continue;
    if ((resp[2] & 0x80) == 0) continue;  // QR must be response (1)
    if ((resp[2] & 0x78) != 0) continue;  // OPCODE must be QUERY (0)
    if ((resp[2] & 0x02) != 0) continue;  // TC truncated
    if ((resp[3] & 0x0f) == 3) return true;  // NXDOMAIN: there is no such name
    if ((resp[3] & 0x0f) != 0) continue;     // any other failure is the server's
    uint16_t qd = static_cast<uint16_t>((resp[4] << 8) | resp[5]);
    uint16_t an = static_cast<uint16_t>((resp[6] << 8) | resp[7]);
    if (qd != 1 || !question_matches(resp, rlen)) continue;
    answered = true;
    size_t off = qlen;
    for (uint16_t i = 0; i < an && off < rlen && *len + 4 <= cap; ++i) {
      off = skip_name(resp, rlen, off);
      if (off + 10 > rlen) break;
      uint16_t rtype = static_cast<uint16_t>((resp[off] << 8) | resp[off + 1]);
      uint16_t rclass = static_cast<uint16_t>((resp[off + 2] << 8) | resp[off + 3]);
      uint16_t rdlen = static_cast<uint16_t>((resp[off + 8] << 8) | resp[off + 9]);
      off += 10;
      if (off + rdlen > rlen) break;
      if (rtype == 1 && rclass == 1 && rdlen == 4) {
        memcpy(out + *len, resp + off, 4);
        *len += 4;
      }
      off += rdlen;
    }
  }
  return answered;
}

// One DNS query as the guest made it, to the servers above in turn; the first reply to it
// (its id, a response) is the answer, whatever its code, except a server failure while
// another server is left to ask. Its length, or 0 where no server answered.
size_t dns_forward(const uint8_t* query, size_t qlen, uint8_t* reply, size_t cap) {
  Nameserver servers[4];
  int nservers = dns_servers(servers);
  size_t got = 0;
  for (int s = 0; s < nservers; ++s) {
    int fd = socket(servers[s].family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) continue;
    timeval tv{3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    ssize_t r = -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&servers[s].addr), servers[s].len) == 0 &&
        send(fd, query, qlen, MSG_NOSIGNAL) == static_cast<ssize_t>(qlen)) {
      // A late answer to an earlier query on a reused port is not this one's.
      for (int tries = 0; tries < 8; ++tries) {
        r = recv(fd, reply, cap, 0);
        if (r < 0 || (r >= 12 && reply[0] == query[0] && reply[1] == query[1] && (reply[2] & 0x80))) break;
        r = -1;
      }
    }
    close(fd);
    if (r < 12) continue;
    got = static_cast<size_t>(r);
    if ((reply[3] & 0x0f) != 2) break;  // SERVFAIL: another server may do better
  }
  return got;
}

// The name's addresses, none only where a DNS server says that there are none. gvproxy answers
// NXDOMAIN for whatever the Mac's getaddrinfo does not find, and that says so too of any name
// while the Mac's own network is away, which iOS would remember for up to a minute. A question
// of another type it passes on to the Mac's DNS servers as it is, so their word is the one that
// counts. Where they never answer (a network that lets no DNS through), getaddrinfo's has to do.
bool resolve4_sure(const char* name, size_t name_len, uint8_t* out, size_t cap, size_t* len) {
  static std::atomic<bool> servers_answer{false};
  for (int look = 0; look < 2; ++look) {
    if (!resolve4_linux_dns(name, name_len, out, cap, len)) return false;
    if (*len || cap < 4 || !name_len || name_len > 253) return true;
    char host[256];
    memcpy(host, name, name_len);
    host[name_len] = 0;
    uint8_t query[512], reply[1500];
    const int qlen = dns_question(host, 6 /* SOA */, query);
    if (qlen <= 0) return true;
    const size_t got = dns_forward(query, static_cast<size_t>(qlen), reply, sizeof reply);
    const int code = got ? reply[3] & 0x0f : -1;
    if (code != 0 && code != 3) return !servers_answer.load(std::memory_order_relaxed);
    servers_answer.store(true, std::memory_order_relaxed);
    if (code == 3) return true;
    // There is such a name: without an IPv4 address, or the network is back since.
  }
  return true;
}
}  // namespace

// proc_pidfdinfo's PROC_PIDFDSOCKETINFO: the socket_info (768 bytes) of descriptor `fd` of the
// process whose /proc entry is `dir`, from what the host's /proc tells of it, which is the same
// for any process: the tables of net/ by the socket's inode give its family, type and protocol,
// its addresses and a TCP socket's state. A socket that none lists (netlink, for one) is
// generic. Its addresses are the guest's: a private loopback port's local socket is UDP at
// 127.0.0.1, a Unix socket's path is under the guest's root. 0, or ENOTSOCK / EBADF.
int socket_fd_info(const char* dir, int fd, uint8_t* soi) {
  char link[96], target[128];
  snprintf(link, sizeof link, "%s/fd/%d", dir, fd);
  ssize_t l = readlink(link, target, sizeof target - 1);
  if (l <= 0) return d::EBADF_;
  target[l] = 0;
  unsigned long ino = 0;
  if (sscanf(target, "socket:[%lu]", &ino) != 1) return d::ENOTSOCK_;
  memset(soi, 0, 768);
  auto put32 = [&](int off, int32_t v) { memcpy(soi + off, &v, 4); };
  enum { kType = 152, kProtocol = 156, kFamily = 160, kKind = 232, kProto = 240 };
  // in_sockinfo: foreign and local port (network order), vflag (INI_IPV4 1, INI_IPV6 2), the
  // foreign and local address (an IPv4 one in the last 4 of the 16 bytes); a TCP socket's
  // tcp_sockinfo goes on with the state at 80.
  auto inet = [&](bool v6, const uint32_t* local, int lport, const uint32_t* foreign, int fport) {
    put32(kProto + 0, htons(static_cast<uint16_t>(fport)));
    put32(kProto + 4, htons(static_cast<uint16_t>(lport)));
    soi[kProto + 24] = v6 ? 2 : 1;
    memcpy(soi + kProto + 32 + (v6 ? 0 : 12), foreign, v6 ? 16 : 4);
    memcpy(soi + kProto + 48 + (v6 ? 0 : 12), local, v6 ? 16 : 4);
  };
  struct Table { const char* name; int family, type, protocol, kind; };
  static const Table kTables[] = {{"tcp", 2, 1, 6, 2},  {"tcp6", 30, 1, 6, 2}, {"udp", 2, 2, 17, 1},
                                  {"udp6", 30, 2, 17, 1}, {"raw", 2, 3, 0, 1},  {"raw6", 30, 3, 0, 1}};
  // Linux's TCP states (1 ESTABLISHED .. 11 CLOSING) as XNU's (0 CLOSED .. 10 TIME_WAIT).
  static const int kTcpState[12] = {0, 4, 2, 3, 6, 9, 10, 0, 5, 8, 1, 7};
  char path[96], line[512];
  for (const Table& t : kTables) {
    snprintf(path, sizeof path, "%s/net/%s", dir, t.name);
    FILE* f = fopen(path, "re");
    if (!f) continue;
    bool found = false;
    while (!found && fgets(line, sizeof line, f)) {
      char la[40], fa[40];
      unsigned lport, fport, state;
      unsigned long inode;
      if (sscanf(line, " %*d: %39[0-9A-Fa-f]:%x %39[0-9A-Fa-f]:%x %x %*s %*s %*s %*d %*d %lu", la, &lport, fa,
                 &fport, &state, &inode) != 6 || inode != ino)
        continue;
      found = true;
      const bool v6 = t.family == 30;
      // Each 32-bit word as the host printed it from memory: back in memory, network order.
      uint32_t local[4] = {}, foreign[4] = {};
      for (int w = 0; w < (v6 ? 4 : 1); ++w) {
        char word[9] = {};
        memcpy(word, la + 8 * w, 8);
        local[w] = static_cast<uint32_t>(strtoul(word, nullptr, 16));
        memcpy(word, fa + 8 * w, 8);
        foreign[w] = static_cast<uint32_t>(strtoul(word, nullptr, 16));
      }
      put32(kFamily, t.family);
      put32(kType, t.type);
      put32(kProtocol, t.protocol);
      put32(kKind, t.kind);
      inet(v6, local, static_cast<int>(lport), foreign, static_cast<int>(fport));
      if (t.kind == 2) put32(kProto + 80, state < 12 ? kTcpState[state] : 0);
    }
    fclose(f);
    if (found) return 0;
  }
  snprintf(path, sizeof path, "%s/net/unix", dir);
  if (FILE* f = fopen(path, "re")) {
    bool found = false;
    while (!found && fgets(line, sizeof line, f)) {
      unsigned type;
      unsigned long inode;
      char name[256] = {};
      if (sscanf(line, "%*s %*x %*x %*x %x %*x %lu %255s", &type, &inode, name) < 2 || inode != ino) continue;
      found = true;
      Address addr;
      auto& un = reinterpret_cast<sockaddr_un&>(addr.storage);
      un.sun_family = AF_UNIX;
      addr.len = offsetof(sockaddr_un, sun_path);
      if (name[0] == '/' && strlen(name) < sizeof un.sun_path) {
        snprintf(un.sun_path, sizeof un.sun_path, "%s", name);
        addr.len += static_cast<socklen_t>(strlen(name) + 1);
      }
      int port = name[0] == '/' ? lo_port(un.sun_path, strlen(un.sun_path) + 1) : -1;
      if (port >= 0) {  // a private loopback port's: UDP at 127.0.0.1
        const uint32_t lo = htonl(kLoopback), none = 0;
        put32(kFamily, 2);
        put32(kType, 2);
        put32(kProtocol, 17);
        put32(kKind, 1);
        inet(false, &lo, port, &none, 0);
        continue;
      }
      put32(kFamily, 1);
      put32(kType, static_cast<int32_t>(type));  // SOCK_STREAM 1, SOCK_DGRAM 2, SOCK_SEQPACKET 5
      put32(kKind, 3);
      // un_sockinfo: the socket's own address at 16 (255 bytes), its peer's at 271.
      uint32_t room = 255;
      if (addr.len > offsetof(sockaddr_un, sun_path)) addr.write_local(soi + kProto + 16, &room);
      else soi[kProto + 16] = 2, soi[kProto + 17] = 1;
    }
    fclose(f);
    if (found) return 0;
  }
  // None of the tables' (one not yet bound, a netlink socket): this process's own can say what
  // it is; another's is generic.
  int family = 0, type = 0, protocol = 0;
  socklen_t len = sizeof family;
  if (strcmp(dir, "/proc/self") || getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &family, &len) != 0) return 0;
  len = sizeof type;
  getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len);
  len = sizeof protocol;
  getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &len);
  const bool in = family == AF_INET || family == AF_INET6;
  if (!in && family != AF_UNIX) return 0;
  put32(kFamily, family == AF_INET6 ? 30 : family);
  put32(kType, type);
  put32(kProtocol, protocol);
  put32(kKind, family == AF_UNIX ? 3 : protocol == IPPROTO_TCP ? 2 : 1);
  if (in) soi[kProto + 24] = family == AF_INET6 ? 2 : 1;
  return 0;
}

// net.idroid.dnsquery: the new value is a DNS query packet, the old one its reply from the
// host's DNS servers (dns_forward). The guest's resolver (guest/dns/idroid-dns.c) passes on
// what the IPv4 path does not answer: SRV, TXT, MX and the like. ETIMEDOUT where no server
// replied; ENOMEM, with the length needed, where the reply does not fit.
Sys dnsquery(const uint64_t* a) {
  constexpr size_t kMax = 4096;
  if (!a[4] || a[5] < 12 || a[5] > kMax || !a[3]) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  if (wifi::offline()) return Sys::fail(d::err(ENETUNREACH));
  uint8_t query[kMax];
  memcpy(query, gp<uint8_t>(a[4]), a[5]);
  // A standard query (QR 0, opcode 0) with one question.
  if ((query[2] & 0xf8) || query[4] || query[5] != 1) return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  uint8_t reply[kMax];
  size_t n = dns_forward(query, a[5], reply, sizeof reply);
  if (!n) return Sys::fail(d::ETIMEDOUT_);
  *len = n;
  if (n > cap) return Sys::fail(d::ENOMEM_);
  if (!a[2] || !vm::range_in_guest(a[2], n)) return Sys::fail(d::EFAULT_);
  memcpy(gp<uint8_t>(a[2]), reply, n);
  return Sys::ok();
}

bool net_loopback(const sockaddr_storage& addr) { return loopback(addr); }

bool net_route_fd(int fd) {
  if (!g_has_routes) return false;
  sockaddr_un local{}, peer{};
  socklen_t len = sizeof local, n = sizeof peer;
  return getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0 &&
         local.sun_family == AF_UNIX && len > offsetof(sockaddr_un, sun_path) + 1 &&
         len <= sizeof local && !local.sun_path[0] &&
         getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &n) == 0 && n == len &&
         !memcmp(&local, &peer, len);
}

bool necp_has_route_watch() { return g_has_necp.load(std::memory_order_acquire); }

// A network-v4 file can outlive its publisher, e.g. a standalone guest
// running against the app root. Check even when inotify is available.
void necp_route_tick() {
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (have_clients()) refresh_route();
  else stop_unused_route_watch();
}

// Called by the epoll thread, independently of any guest call on the descriptor.
void necp_route_event() {
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (g_route_source < 0) return;  // last client already closed
  alignas(inotify_event) char buf[4096];
  ssize_t n = read(g_route_source, buf, sizeof buf);
  for (ssize_t pos = 0; pos < n;) {
    const auto* e = reinterpret_cast<const inotify_event*>(buf + pos);
    if ((e->mask & IN_Q_OVERFLOW) || (e->len && !strcmp(e->name, "network-v4"))) {
      refresh_route();
      break;
    }
    pos += sizeof(*e) + e->len;
  }
}

// write() and writev() on a local datagram socket: as a send there, a full receiver is ENOBUFS
// at once instead of Linux's wait (local_dgram()). A boot task whose descriptor 2 is free gets
// its syslog socket there, and its messages to stderr go into that socket before logd reads it.
// False where the descriptor is not such a socket and the caller is to write as usual.
bool net_dgram_write(int fd, const iovec* iov, int count, long* r) {
  if (!local_dgram(fd)) return false;
  msghdr msg{};
  msg.msg_iov = const_cast<iovec*>(iov);
  msg.msg_iovlen = static_cast<size_t>(count);
  *r = sendmsg(fd, &msg, MSG_DONTWAIT);
  // A connected private loopback socket whose server restarted is connected again (as send's).
  if (*r < 0 && net_lo_reconnect(fd)) *r = sendmsg(fd, &msg, MSG_DONTWAIT);
  if (*r < 0 && errno == EAGAIN) errno = ENOBUFS;
  return true;
}

bool net_ctl_fd(int fd) {
  if (!g_has_nstat.load(std::memory_order_acquire) || fd < 0) return false;
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (const auto& s : g_ctl_sockets)
    if (s.fd == fd && s.ctl_id == kNstatCtlId) return true;
  return false;
}

Sys net_ctl_write(int fd, const void* buf, size_t len) {
  if (len > 65536) return Sys::fail(d::EINVAL_);
  if (!buf && len) return Sys::fail(d::EFAULT_);
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  for (auto& s : g_ctl_sockets) {
    if (s.fd == fd && s.ctl_id == kNstatCtlId) {
      ntstat::handle_message(s, static_cast<const uint8_t*>(buf), len);
      return Sys::ok(len);
    }
  }
  return Sys::fail(d::EBADF_);
}

bool net_stream_disconnected(int fd) {
  pollfd event{fd, 0, 0};
  int rc;
  do { rc = poll(&event, 1, 0); } while (rc < 0 && errno == EINTR);
  if (rc <= 0 || !(event.revents & POLLHUP)) return false;
  int type = 0;
  socklen_t size = sizeof type;
  if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_STREAM) return false;
  int state = socket_flags::get(fd);
  if (state & socket_flags::Unconnected) return false;  // fresh streams report HUP too
  if (state & socket_flags::WriteShut) return true;
  std::lock_guard<std::mutex> lock(g_ctl_lock);
  if (g_pair_ends.empty()) return true;
  const uint64_t cookie = socket_cookie(fd);
  for (const auto& [peer_fd, end] : g_pair_ends) {
    if (end.peer == cookie && socket_cookie(peer_fd) == end.cookie) return false;
  }
  return true;
}

void net_fd_closed(int fd) {
  set_inert_ctl(fd, false);
  ctl_close(fd);
  wifi::on_fd_closed(fd);
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (fd == g_route_source) {
    g_route_source = -1;
    start_route_watch();
    return;
  }
  auto* desc = necp_descriptor(fd);
  if (!desc) return;
  std::erase(desc->fds, fd);
  if (desc->fds.empty()) {
    std::erase_if(g_necp, [](const auto& d) { return d.fds.empty(); });
    stop_unused_route_watch();
    g_has_necp = !g_necp.empty();
  }
}

void necp_duplicated(int from, int to, bool clofork, bool fileport) {
  if (from == to) return;
  {
    std::lock_guard<std::mutex> lock(g_ctl_lock);
    auto it = g_pair_ends.find(from);
    if (it != g_pair_ends.end() && socket_cookie(to) == it->second.cookie)
      g_pair_ends.insert_or_assign(to, it->second);
  }
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (auto* desc = necp_descriptor(from)) desc->fds.push_back({to, clofork, fileport});
}

// Darwin's FD_CLOFORK (sys/fcntl.h) has no Linux fcntl counterpart.
int necp_clofork(int fd, int flags) {
  if (!g_has_necp) return 0;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  for (auto& desc : g_necp) {
    for (auto& f : desc.fds) {
      if (f.number != fd) continue;
      if (flags >= 0) f.clofork = flags & 2;
      return f.clofork ? 2 : 0;
    }
  }
  return 0;
}

void necp_before_fork() { g_necp_lock.lock(); g_ctl_lock.lock(); }
void necp_after_fork() { g_ctl_lock.unlock(); g_necp_lock.unlock(); }

// XNU necp_open sets FP_CLOFORK and FP_CLOEXEC. A plain duplicate clears
// both. Apply CLOFORK before spawn file actions, CLOEXEC after them.
void necp_reset(NecpReset how) {
  {
    std::lock_guard<std::mutex> lock(g_ctl_lock);
    if (how == NecpReset::Exec || how == NecpReset::Fork) {
      for (const auto& s : g_ctl_sockets)
        if (s.peer >= 0) close(s.peer);
      g_ctl_sockets.clear();
      g_has_nstat.store(false, std::memory_order_release);
    }
  }
  if (!g_has_necp) return;
  std::lock_guard<std::mutex> lock(g_necp_lock);
  if (g_route_source >= 0) close(g_route_source);
  g_route_source = -1;
  // Keep these numbers occupied until any surviving clients have their new
  // watch and epoll. Otherwise a just-closed fd still looks open to the child.
  std::vector<int> closing;
  for (auto& desc : g_necp) {
    std::erase_if(desc.fds, [&](const auto& f) {
      // fileport owns its private duplicate across exec and has already closed
      // it in a forked child. Only remove the child's bookkeeping here.
      if (f.fileport) return how != NecpReset::Exec;
      bool drop = how == NecpReset::Exec ? (fcntl(f.number, F_GETFD) & FD_CLOEXEC) : f.clofork;
      if (!drop) return false;
      closing.push_back(f.number);
      return true;
    });
  }
  std::erase_if(g_necp, [](const auto& d) { return d.fds.empty(); });
  g_has_necp = !g_necp.empty();
  if (how != NecpReset::Spawn && have_clients()) {
    start_route_watch();
    refresh_route();
  }
  for (int fd : closing) close(fd);
}

// A private loopback socket's name goes when its last descriptor does (in any process: a
// duplicate keeps it): net_lo_closing gives its port before a close, net_lo_closed takes the
// name away after it if nothing has it now. A name left by a process that ended is taken
// over by the next socket for the port (lo_convert).
int net_lo_closing(int fd) { return g_has_loopback ? lo_bound_port(fd) : -1; }

// After a failed send without an address (errno as the host left it): a connected private
// socket whose server went away is connected again to its port's server, if one is there now
// (true: send again). Otherwise its send is refused, as a connected UDP socket's is.
bool net_lo_reconnect(int fd) {
  int error = errno;
  if (error != ECONNREFUSED && error != ENOTCONN) return false;
  int own = g_has_loopback ? lo_bound_port(fd) : -1;
  int port = own < 0 ? 0 : g_lo_peers[own].load();
  if (!port) {
    errno = error;
    return false;
  }
  LoDir dir;
  sockaddr_un un{};
  socklen_t len = 0;
  if (lo_name(static_cast<uint32_t>(port), &un, &len, dir) && connect(fd, reinterpret_cast<sockaddr*>(&un), len) == 0)
    return true;
  errno = ECONNREFUSED;
  return false;
}

void net_lo_closed(int port) {
  LoDir dir;
  sockaddr_un un{};
  socklen_t len = 0;
  if (port >= 0 && lo_name(static_cast<uint32_t>(port), &un, &len, dir) && lo_stale(un, len)) unlink(un.sun_path);
}

// A name's IPv4 addresses, asked of the servers in /etc/resolv.conf over UDP: a static program
// has no resolver of its own.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ' || name[i] == '"' || name[i] == '\\')
      return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  *len = 0;
  if (!cap) return Sys::ok();
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  if (!resolve4_sure(name, a[5], gp<uint8_t>(a[2]), cap, len)) return Sys::fail(d::ETIMEDOUT_);
  return Sys::ok();
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) {
        set_inert_ctl(pair[0], false);
        set_inert_ctl(pair[1], false);
        if (domain == AF_UNIX && a[1] == SOCK_STREAM) {
          uint64_t a0 = socket_cookie(pair[0]), a1 = socket_cookie(pair[1]);
          if (a0 && a1) {
            std::lock_guard<std::mutex> lock(g_ctl_lock);
            g_pair_ends[pair[0]] = {a0, a1};
            g_pair_ends[pair[1]] = {a1, a0};
          }
        }
        memcpy(gp<void>(a[3]), pair, sizeof pair);
      }
      return true;
    }
    case B_connectx: {
      // Argument failures before dst.read leave the socket as it was: still waiting (kevent.h).
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[6] && !vm::range_in_guest(a[6], sizeof(size_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if ((ep.srcif && ep.srcif != kInterfaceIndex) || a[5]) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating.
      if (!e && dst.storage.ss_family == AF_INET &&
          reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443) &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len, true);
        bool done = false;
        if (!e) e = lo_route(fd, src, true, &done);
        if (!e && !done && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      bool done;
      if (!e) e = lo_route(fd, dst, false, &done);
      *out = e ? Sys::fail(e) : lo_connected(fd, dst, connect_socket(fd, dst));
      if (!out->err || out->err == d::EINPROGRESS_) {
        if (a[6]) *gp<size_t>(a[6]) = 0;
        if (a[7]) *gp<uint32_t>(a[7]) = 1;
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2], n == B_bind);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32) {
        if (a[2] >= 8 && vm::range_in_guest(a[1], 8)) {
          uint32_t ctl_id = 0;
          memcpy(&ctl_id, gp<uint8_t>(a[1]) + 4, 4);
          ctl_connect(fd, ctl_id);
        }
        *out = Sys::ok();  // PF_SYSTEM control socket
      } else if (e) *out = Sys::fail(e);
      else {
        bool done = false;
        if ((e = lo_route(fd, addr, n == B_bind, &done))) *out = Sys::fail(e);
        else if (done) *out = Sys::ok();
        else *out = n == B_bind ? bind_socket(fd, addr) : lo_connected(fd, addr, connect_socket(fd, addr));
      }
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kAddressMax)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len));
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      if (net_ctl_fd(fd)) {
        if (a[2] > 65536) { *out = Sys::fail(d::EINVAL_); return true; }
        if (a[2] && !vm::range_in_guest(a[1], a[2])) { *out = Sys::fail(d::EFAULT_); return true; }
        *out = net_ctl_write(fd, gp<void>(a[1]), a[2]);
        return true;
      }
      if (torch::is_inherited_writable(fd)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      bool done;
      if (!e && a[4]) e = lo_route(fd, addr, false, &done);
      bool dgram = !e && local_dgram(fd);
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (is_inert_ctl(fd) || dgram ? MSG_DONTWAIT : 0);
      auto send = [&] {
        return sendto(fd, gp<void>(a[1]), a[2], sflags, a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0);
      };
      long r = e ? -1 : send();
      if (!e && r < 0 && !a[4] && net_lo_reconnect(fd)) r = send();
      *out = e ? Sys::fail(e) : guest_send_result(fd, a[3], addr, dgram, r, a[2]);
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel: {
      const bool recv = n == B_recvmsg || n == B_recvmsg_nocancel;
      if (!recv && torch::is_inherited_writable(fd)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      *out = socket_message(fd, a[1], a[2], recv);
      return true;
    }
    case B_listen:
      *out = listen_socket(fd, static_cast<int>(a[1]));
      if (!out->err) kevent::socket_ready(fd);
      return true;
    case B_accept: case B_accept_nocancel: *out = accept_socket(fd, a[1], a[2]); return true;
    case B_shutdown:
      *out = host(shutdown(fd, a[1]));
      if (!out->err && (a[1] == SHUT_WR || a[1] == SHUT_RDWR))
        socket_flags::update(fd, socket_flags::WriteShut, true);
      return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = necp_open(); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
