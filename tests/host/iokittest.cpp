// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of IOKit's registry and property tables (kernel/iokit.cpp): a registry made
// from a small tree answers the registry MIG routines as XNU's IOUserClient does.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../kernel/battery.h"
#include "../../kernel/commpage.h"
#include "../../kernel/gpu.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/identity.h"
#include "../../kernel/iokit.h"
#include "../../kernel/ipc.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/mig.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"
#include "../../kernel/vt.h"

// The rest of the kernel is not part of this unit: the host hooks iokit.cpp links against
// are stubbed here; the shared arena and its lock are the real ones (kernel/shm.cpp), and
// so is path resolution (kernel/path.cpp), which finds the registry.
namespace idroid {

int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*, bool) { return 0; }

namespace vm {
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { return 1; }
int deallocate(uint64_t, uint64_t) { return 0; }
}  // namespace vm

namespace identity {
unsigned display_scale() { return 2; }
bool mac() { return false; }
bool vision() { return false; }
bool g_home = false;
bool home() { return g_home; }
bool tv() { return home(); }
const Identity& get() {
  static Identity i;
  return i;
}
}  // namespace identity

namespace proc {
Cred& cred() {
  static Cred cr{};
  return cr;
}
Transfers& transfers() {
  static Transfers t{};
  return t;
}
}  // namespace proc

namespace commpage {
uint64_t absolute_time() { return 0; }
}  // namespace commpage

namespace gpu {
bool present() { return false; }
bool kept_from_here() { return false; }
int32_t open(uint32_t) { return 0; }
void close(uint32_t) {}
int32_t method(uint32_t, uint32_t, const std::vector<uint64_t>&, const std::string&, uint64_t,
               std::vector<uint64_t>&, std::vector<uint8_t>&) { return 0; }
uint64_t event_port_open() { return 0; }
int32_t event_method(uint64_t, uint32_t, const std::vector<uint64_t>&, std::vector<uint64_t>&) { return 0; }
bool event_wait(uint64_t, uint64_t, uint32_t) { return true; }
void event_signal(uint64_t, uint64_t) {}
bool present_surface(uint32_t, bool*, uint64_t, uint64_t, uint64_t) { return false; }
}  // namespace gpu

namespace vt {
bool offered() { return false; }
bool told_virtual() { return false; }
int32_t open(uint32_t) { return -1; }
int32_t set_port(uint32_t, uint32_t, uint32_t) { return -1; }
int32_t method(uint32_t, uint32_t, const std::vector<uint64_t>&, const std::string&,
               std::vector<uint64_t>&) { return -1; }
void close(uint32_t) {}
}  // namespace vt

namespace hostlink {
int g_refresh_hz = 60;
void start() {}
void set_input_sink(InputSink) {}
void power(bool) {}
void sensor_interval(Sensor, uint32_t) {}
void set_scanout(bool (*)(Picture*), void (*)()) {}
void changed(bool) {}
}  // namespace hostlink

namespace battery {
bool current(Report*, int64_t*) { return false; }
uint64_t add_interest(uint32_t, const uint64_t[8], uint64_t) { return 0; }
}  // namespace battery

namespace iosurface {
bool hold(uint32_t, Props*, void**) { return false; }
void unhold(uint32_t) {}
void cpu_reads(uint32_t) {}
int32_t method(uint32_t, const std::vector<uint64_t>&, const std::string&, const Props*,
               std::vector<uint64_t>&, std::vector<uint8_t>&) { return -1; }
uint64_t trap(uint32_t, const uint64_t*) { return 0; }
bool read_values(uint32_t, uint32_t*, std::vector<uint8_t>*) { return false; }
int32_t write_values(uint32_t, const std::vector<uint8_t>&, uint32_t*) { return -1; }
int32_t update_values(uint32_t,
                      int32_t (*)(const uint8_t*, size_t, std::vector<uint8_t>&, void*),
                      void*, uint32_t*) { return -1; }
}  // namespace iosurface

namespace ipc {
mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  if (name >= 0x4000) {
    if (data) *data = name - 0x4000;
    return mig::Kobj::kIoObject;
  }
  return mig::Kobj::kNone;
}
uint32_t kobject_port(mig::Kobj, uint64_t data) { return 0x4000 + static_cast<uint32_t>(data); }
uint32_t io_object_port(uint32_t node) { return 0x4000 + node; }
uint64_t kernel_send(uint32_t, uint32_t, const uint8_t*, uint32_t, uint64_t) { return 0; }
}  // namespace ipc

}  // namespace idroid

using namespace idroid;

// ---- a small OSSerializeBinary writer, for the registry file ------------------------------
// The format kernel/iokit.cpp reads (tools/fwprep/registry.go writes it): a 0xd3
// signature, then objects whose tag word is the type, the length and, on the last object
// of a collection, the end bit. A number's payload is always 8 bytes (XNU's
// OSSerializeBinary), a symbol's length counts its NUL, and payloads pad to 4.

struct Val {
  enum Kind { kStr, kNum, kBool, kData, kDict, kArr } kind = kStr;
  std::string s;
  uint64_t n = 0;
  bool b = false;
  std::vector<std::pair<std::string, Val>> dict;
  std::vector<Val> arr;
  Val() = default;
  explicit Val(const char* x) : kind(kStr), s(x) {}
  Val(std::string x) : kind(kStr), s(std::move(x)) {}
  Val(uint64_t x) : kind(kNum), n(x) {}
  Val(int x) : kind(kNum), n(static_cast<uint64_t>(x)) {}
  Val(bool x) : kind(kBool), b(x) {}
  static Val data(std::string x) { Val v; v.kind = kData; v.s = std::move(x); return v; }
  static Val dictOf(std::vector<std::pair<std::string, Val>> x) { Val v; v.kind = kDict; v.dict = std::move(x); return v; }
  static Val arrOf(std::vector<Val> x) { Val v; v.kind = kArr; v.arr = std::move(x); return v; }
};

static void put32(std::string& o, uint32_t w) { o.append(reinterpret_cast<const char*>(&w), 4); }
static void put64(std::string& o, uint64_t w) { o.append(reinterpret_cast<const char*>(&w), 8); }
static void putBytes(std::string& o, const char* p, size_t n) {
  o.append(p, n);
  while (o.size() & 3) o.push_back(0);
}

static void encode(const Val& v, bool last, std::string& o) {
  const uint32_t end = last ? 0x80000000u : 0;
  switch (v.kind) {
    case Val::kStr:
      put32(o, 0x09000000u | end | static_cast<uint32_t>(v.s.size()));
      putBytes(o, v.s.data(), v.s.size());
      break;
    case Val::kData:
      put32(o, 0x0a000000u | end | static_cast<uint32_t>(v.s.size()));
      putBytes(o, v.s.data(), v.s.size());
      break;
    case Val::kNum:
      put32(o, 0x04000000u | end | 64);
      o.append(reinterpret_cast<const char*>(&v.n), 8);
      break;
    case Val::kBool:
      put32(o, 0x0b000000u | end | (v.b ? 1u : 0u));
      break;
    case Val::kDict:
      // The last value of a collection carries the end bit, and so does a collection
      // that is itself the last object of its parent (XNU OSSerializeBinary).
      put32(o, 0x01000000u | end | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        put32(o, 0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        putBytes(o, v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        encode(v.dict[i].second, i + 1 == v.dict.size(), o);
      }
      break;
    case Val::kArr:
      put32(o, 0x02000000u | end | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) encode(v.arr[i], i + 1 == v.arr.size(), o);
      break;
  }
}

// ---- requests -----------------------------------------------------------------------------

static void putCStr(std::string& o, const char* x) {
  put32(o, 0);
  put32(o, static_cast<uint32_t>(strlen(x) + 1));
  o.append(x, strlen(x) + 1);
  while (o.size() & 3) o.push_back(0);
}

static int32_t ask(uint32_t id, uint32_t kobj_data, const std::string& data, std::string* payload = nullptr,
                   mig::Kobj kind = mig::Kobj::kIoObject) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = reinterpret_cast<const uint8_t*>(data.data());
  rq.data_size = static_cast<uint32_t>(data.size());
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out)) return 0x7fffffff;
  if (payload) payload->assign(out.payload.begin(), out.payload.end());
  return out.ret;
}

// A request that answers with one port: what it names (the ipc stubs above: 0x4000 + its data).
static uint64_t ask_port(uint32_t id, mig::Kobj kind, uint64_t kobj_data, const std::string& data = {}) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = reinterpret_cast<const uint8_t*>(data.data());
  rq.data_size = static_cast<uint32_t>(data.size());
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out) || out.ret || out.ports.size() != 1 || out.ports[0] < 0x4000) return ~0ull;
  return out.ports[0] - 0x4000;
}

static std::string inbandFrom(const std::string& payload) {
  if (payload.size() < 4) return {};
  uint32_t n = 0;
  memcpy(&n, payload.data(), 4);
  if (4 + n > payload.size()) return {};
  return payload.substr(4, n);
}

static uint32_t u32At(const std::string& s, size_t at) {
  uint32_t v = 0;
  memcpy(&v, s.data() + at, 4);
  return v;
}

static int failures;

static void expect(const char* what, int32_t got, int32_t want) {
  if (got != want) {
    printf("FAIL %s: %#x, want %#x\n", what, static_cast<uint32_t>(got), static_cast<uint32_t>(want));
    ++failures;
  } else {
    printf("ok   %s: %#x\n", what, static_cast<uint32_t>(got));
  }
}

static constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);
static constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);

// AppleKeyStore selector 17 (aks_get_device_state) and 35 (aks_get_extended_device_state, read by
// SpringBoard) answer the same DER set, sls = 3: a device without a passcode.
static void test_keystore() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleKeyStore</string></dict>");
  put32(type, 0);
  const uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  expect("find AppleKeyStore", node == ~0ull ? -1 : 0, 0);
  if (node == ~0ull) return;
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open AppleKeyStore", conn == ~0ull ? -1 : 0, 0);
  if (conn == ~0ull) return;
  auto call = [&](uint32_t selector, uint32_t inband_out, std::string* payload) {
    std::string req;
    put32(req, selector);
    put32(req, 1);
    put64(req, 1);  // the keybag handle
    put32(req, 0);
    put64(req, 0);  // ool_input
    put64(req, 0);  // ool_input_size
    put32(req, inband_out);
    put32(req, 0);  // scalar_out
    put64(req, 0);  // ool_addr
    put64(req, 0);  // ool_out
    return ask(2865, static_cast<uint32_t>(conn), req, payload, mig::Kobj::kIoConnect);
  };
  const std::string sls("\x31\x0a\x30\x08\x0c\x03sls\x02\x01\x03", 12);
  std::string p17, p35;
  expect("AppleKeyStore device state", call(17, 64, &p17), 0);
  expect("AppleKeyStore device state is sls=3", inbandFrom(p17) == sls, 1);
  expect("AppleKeyStore extended device state", call(35, 4096, &p35), 0);
  expect("AppleKeyStore extended device state is sls=3", inbandFrom(p35) == sls, 1);
  expect("AppleKeyStore selectors 17 and 35 reply alike", inbandFrom(p17) == inbandFrom(p35), 1);
}

static void putInband(std::string& o, const void* p, size_t n) {
  put32(o, static_cast<uint32_t>(n));
  if (n) o.append(reinterpret_cast<const char*>(p), n);
  while (o.size() & 3) o.push_back(0);
}

static std::string cstrFrom(const std::string& payload) {
  if (payload.size() < 8) return {};
  uint32_t n = 0;
  memcpy(&n, payload.data() + 4, 4);
  if (8 + n > payload.size()) return {};
  std::string s = payload.substr(8, n);
  while (!s.empty() && s.back() == 0) s.pop_back();
  return s;
}

static mig::ReplySpec call_method(uint64_t conn, uint32_t selector, const std::vector<uint64_t>& scalars,
                                  const void* in_data, size_t in_size, uint32_t inband_out,
                                  uint32_t scalar_out = 0, uint64_t ool_addr = 0, uint64_t ool_out = 0,
                                  bool async = false, uint64_t ool_in = 0, uint64_t ool_in_size = 0) {
  std::string body;
  if (async) put32(body, 0);  // nref = 0
  put32(body, selector);
  put32(body, static_cast<uint32_t>(scalars.size()));
  for (uint64_t s : scalars) put64(body, s);
  putInband(body, in_data, in_size);
  put64(body, ool_in);
  put64(body, ool_in_size);
  put32(body, inband_out);
  put32(body, scalar_out);
  put64(body, ool_addr);
  put64(body, ool_out);

  mig::Request rq{};
  rq.id = async ? 2866u : 2865u;
  rq.kobj_data = conn;
  rq.body = reinterpret_cast<const uint8_t*>(body.data());
  rq.size = static_cast<uint32_t>(24 + body.size());
  rq.data = reinterpret_cast<const uint8_t*>(body.data());
  rq.data_size = static_cast<uint32_t>(body.size());
  mig::ReplySpec out;
  if (!iokit::serve(mig::Kobj::kIoConnect, rq, out)) out.ret = 0x7fffffff;
  return out;
}

// A HomeView's local user volume (from tiann/iDroid#4356).
static void test_user_volume() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleAPFSContainer</string></dict>");
  put32(type, 0);
  const auto iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const auto node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  const auto conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open APFS container", conn != ~0ull, 1);
  if (conn == ~0ull) return;
  char request[504] = "apfsuuid";
  strcpy(request + 56, "00000000-0000-4000-8000-000000000001");
  auto create = [&] { return call_method(conn, 0, {}, request, sizeof request, 4); };
  uint32_t index = 7;
  auto role = [&] { return call_method(conn, 9, {}, &index, sizeof index, 2); };
  expect("no extra User volume on phone", role().ret != 0, 1);
  expect("phone cannot create user volume", create().ret != 0, 1);
  identity::g_home = true;
  request[56] = '/';
  expect("reject malformed user volume label", create().ret != 0, 1);
  request[56] = '0';
  auto reply = create();
  expect("create user volume", reply.ret, 0);
  expect("user volume index", inbandFrom(std::string(reply.payload.begin(), reply.payload.end())) ==
                                    std::string(reinterpret_cast<char*>(&index), 4), 1);
  reply = role();
  expect("guest User role", inbandFrom(std::string(reply.payload.begin(), reply.payload.end())) ==
                                 std::string("\x02\0", 2), 1);
  expect("repeat user volume request", create().ret, 0);
  auto lookup = [](const std::string& name) {
    std::string filter;
    putCStr(filter, ("<dict><key>IONameMatch</key><string>" + name + "</string></dict>").c_str());
    return ask_port(2873, mig::Kobj::kIoMain, 0, filter);
  };
  const auto volume = lookup(request + 56);
  expect("find volume by persona name", volume != ~0ull, 1);
  if (volume != ~0ull) {
    std::string result, plane, path;
    expect("read volume name", ask(2810, volume, {}, &result), 0);
    expect("name round trip", cstrFrom(result) == request + 56 && lookup(cstrFrom(result)) == volume, 1);
    putCStr(plane, "IOService");
    expect("read guest path", ask(2826, volume, plane, &result), 0);
    expect("path uses persona", cstrFrom(result) == std::string("IOService:/AppleAPFSContainer/") + (request + 56), 1);
    putCStr(path, cstrFrom(result).c_str());
    expect("path round trip", ask_port(2809, mig::Kobj::kIoMain, 0, path) == volume, 1);
  }
  request[56] = '1';
  expect("preserve existing user volume", create().ret != 0, 1);
  identity::g_home = false;
}

// TimeSync's clocks, as clocksyncd reaches them (kernel/iokit.cpp): answers of a Mac's own.
static void test_time_sync() {
  auto lookup = [](const char* cls) {
    std::string match;
    putCStr(match, (std::string("<dict><key>IOProviderClass</key><string>") + cls + "</string></dict>").c_str());
    return ask_port(2802, mig::Kobj::kIoIterator, ask_port(2804, mig::Kobj::kIoObject, 0, match));
  };
  std::string type;
  put32(type, 42);
  const auto conn = ask_port(2862, mig::Kobj::kIoObject, lookup("IOTimeSyncDaemonService"), type);
  expect("open TimeSync's daemon service", conn != ~0ull, 1);
  if (conn == ~0ull) return;
  // The answer's scalars follow its (empty) struct: a count, then each.
  auto call = [&](uint32_t selector, std::vector<uint64_t> in, uint32_t room, std::vector<uint64_t>* got) {
    auto reply = call_method(conn, selector, in, nullptr, 0, 0, room);
    const std::string p(reply.payload.begin(), reply.payload.end());
    got->clear();
    for (uint32_t k = 0; !reply.ret && k < room && 8 + 8 * (k + 1) <= p.size(); ++k) {
      uint64_t v;
      memcpy(&v, p.data() + 8 + 8 * k, 8);
      got->push_back(v);
    }
    return reply.ret;
  };
  std::vector<uint64_t> got;
  auto open = [&](const char* cls, uint64_t client_type) -> uint64_t {
    std::string id;
    expect("registry entry id", ask(2871, lookup(cls), {}, &id), 0);
    uint64_t entry = 0;
    if (id.size() >= 8) memcpy(&entry, id.data(), 8);
    expect("open a TimeSync client", call(0, {4, 100, entry, client_type}, 1, &got), 0);
    return got.empty() ? 0 : got[0];
  };
  const uint64_t manager = open("IOTimeSyncClockManager", 42), clock = open("IOTimeSyncTranslationMach", 42),
                 domain = open("IOTimeSyncDomain", 42), sync = open("IOTimeSyncDomain", 24);
  expect("TimeSync time is mach time", !call(1, {manager, 15}, 1, &got) && got == std::vector<uint64_t>{1}, 1);
  expect("mach time to nanoseconds",
         !call(1, {clock, 0, 8012347852448, 0}, 2, &got) && got == std::vector<uint64_t>{333847827185333, 0}, 1);
  expect("nanoseconds to mach time",
         !call(1, {clock, 1, 333847827185333, 0}, 2, &got) && got == std::vector<uint64_t>{8012347852447, 0}, 1);
  expect("times in a row", !call(1, {clock, 4, 24000000, 48000000}, 2, &got) &&
                               got == std::vector<uint64_t>{1000000000, 2000000000}, 1);
  expect("the clock is locked", !call(1, {domain, 2}, 1, &got) && got == std::vector<uint64_t>{2}, 1);
  expect("the last sync", !call(1, {domain, 52}, 9, &got) && got.size() == 9 && got[0] == got[2] && got[6] == 1, 1);
  expect("no room for the answer", call(1, {domain, 52}, 1, &got) != 0, 1);
  expect("syncs wanted", call(1, {sync, 0}, 0, &got), 0);
  expect("close a TimeSync client", call(0, {5, 100, clock}, 0, &got), 0);
  expect("a closed client answers nothing", call(1, {clock, 2}, 1, &got) != 0, 1);
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax];
  snprintf(root, sizeof root, "%s/iokittest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }
  char dir[path::kMax], file[path::kMax];
  snprintf(dir, sizeof dir, "%s/System/Library/Caches/idroid", root);
  std::string mk = std::string("mkdir -p ") + dir;
  if (system(mk.c_str()) != 0) {
    fprintf(stderr, "mkdir -p failed\n");
    return 2;
  }
  snprintf(file, sizeof file, "%s/registry.bin", dir);

  // A registry of three entries: the root, one service with a number, a bool, a string
  // and data property, and an AppleKeyStore.
  Val service = Val::dictOf({
      {"name", Val("chosen")},
      {"class", Val("TestService")},
      {"chain", Val::arrOf({Val("TestService"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(2)},
      {"planes", Val(1)},
      {"props", Val::dictOf({
          {"display-scale", Val::data(std::string("\x03\0\0\0", 4))},
          {"Numeric", Val(100)},
          {"Flag", Val(true)},
          {"Text", Val("hello")},
          {"Blob", Val::data(std::string("\x01\x02", 2))},
      })},
      {"children", Val::arrOf({})},
  });
  Val user = Val::dictOf({
      {"name", Val("User")},
      {"class", Val("AppleAPFSVolume")},
      {"chain", Val::arrOf({Val("AppleAPFSVolume"), Val("IOService")})},
      {"id", Val(24)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val apfs = Val::dictOf({
      {"name", Val("AppleAPFSContainer")},
      {"class", Val("AppleAPFSContainer")},
      {"chain", Val::arrOf({Val("AppleAPFSContainer"), Val("IOService")})},
      {"id", Val(23)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({user})},
  });
  Val resources = Val::dictOf({
      {"name", Val("IOResources")},
      {"class", Val("IOResources")},
      {"chain", Val::arrOf({Val("IOResources"), Val("IOService")})},
      {"id", Val(25)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val rootVal = Val::dictOf({
      {"name", Val("Root")},
      {"class", Val("IORegistryEntry")},
      {"chain", Val::arrOf({Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(1)},
      {"planes", Val(3)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({service, resources,
                               Val::dictOf({
                                   {"name", Val("keystore")},
                                   {"class", Val("AppleKeyStore")},
                                   {"chain", Val::arrOf({Val("AppleKeyStore"), Val("IOService")})},
                                   {"id", Val(3)},
                                   {"planes", Val(1)},
                                   {"props", Val::dictOf({})},
                                   {"children", Val::arrOf({})},
                               }),
                               apfs})},
  });
  std::string registry = std::string("\xd3\x00\x00\x00", 4);
  encode(rootVal, true, registry);
  if (FILE* f = fopen(file, "wb")) {
    fwrite(registry.data(), 1, registry.size(), f);
    fclose(f);
  } else {
    fprintf(stderr, "cannot write %s\n", file);
    return 2;
  }

  shm::init();
  identity::g_home = true;  // TimeSync's services are an Apple TV's and a HomeView's
  iokit::init();
  path::set_root(root);

  std::string payload;
  // io_registry_entry_get_property_bytes (2812): a bool is "Yes"/"No", as XNU's
  // is_io_registry_entry_get_property_bytes makes it; a missing property is
  // kIOReturnNoResources; a buffer too small is kIOReturnIPCError, with nothing copied.
  std::string flag;
  putCStr(flag, "Flag");
  put32(flag, 16);
  expect("get_property_bytes bool", ask(2812, 1, flag, &payload), 0);
  identity::g_home = false;  // the first question read the registry
  if (payload.size() < 4 || u32At(payload, 0) != 4 || payload.substr(4, 4) != std::string("Yes\0", 4)) {
    printf("FAIL get_property_bytes bool: the payload is not Yes\\0\n");
    ++failures;
  }
  std::string scale;
  putCStr(scale, "display-scale");
  put32(scale, 4);
  expect("chosen display-scale", ask(2812, 1, scale, &payload), 0);
  if (payload.size() < 8 || u32At(payload, 0) != 4 || u32At(payload, 4) != 2) {
    printf("FAIL chosen display-scale: expected 2x\n");
    ++failures;
  }
  std::string miss;
  putCStr(miss, "Missing");
  put32(miss, 16);
  expect("get_property_bytes missing", ask(2812, 1, miss), kIOReturnNoResources);
  std::string text;
  putCStr(text, "Text");
  put32(text, 2);
  expect("get_property_bytes short buffer", ask(2812, 1, text), kIOReturnIPCError);

  test_keystore();
  test_user_volume();

  test_time_sync();

  std::string rm = std::string("rm -rf ") + root;
  system(rm.c_str());

  printf(failures ? "FAILED\n" : "done\n");

  return failures != 0;
}
