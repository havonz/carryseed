// SPDX-License-Identifier: GPL-3.0-or-later
#include "acl.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "darwin.h"
#include "path.h"
#include "proc.h"
#include "trap.h"

namespace idroid::acl {
namespace d = darwin;
namespace {
constexpr char kAttr[] = "user.idroid.acl";
constexpr uint32_t kInherited = 0x10, kFile = 0x20, kDirectory = 0x40, kLimit = 0x80, kOnly = 0x100;
constexpr uint32_t kNoInherit = 1u << 17;
constexpr uint32_t kImmutable = 0x2u | 0x4u | 0x20000u | 0x40000u;

bool valid_header(const FileSec& fs) {
  return fs.magic == kMagic && (fs.count == kNone || fs.count <= kMax);
}

int validate(const FileSec& fs) {
  if (fs.count == kNone) return 0;
  for (uint32_t i = 0; i < fs.count; ++i) {
    unsigned kind = fs.entries[i].flags & 15;
    if (kind != 1 && kind != 2) return d::EINVAL_;
  }
  return 0;
}
}  // namespace

// Guest principals must never resolve against the Linux VM's accounts.
// The guest group database is shared by all descendants of the first task.
static std::unordered_set<uint64_t> memberships;
static bool active;

void init_groups() {
  active = true;  // path resolution also runs before guest credentials exist
  char hp[path::kMax];
  if (path::resolve("/private/etc/passwd", true, hp)) return;
  FILE* fp = fopen(hp, "r");
  if (!fp) return;
  std::unordered_map<std::string, uint32_t> users;
  while (const auto* user = fgetpwent(fp)) users[user->pw_name] = user->pw_uid;
  fclose(fp);
  if (path::resolve("/private/etc/group", true, hp)) return;
  fp = fopen(hp, "r");
  if (!fp) return;
  while (const auto* group = fgetgrent(fp)) {
    for (char** name = group->gr_mem; name && *name; ++name) {
      auto it = users.find(*name);
      if (it != users.end()) memberships.insert((uint64_t(it->second) << 32) | group->gr_gid);
    }
  }
  fclose(fp);
}

static bool in_group(uint32_t uid, uint32_t gid, uint32_t group) {
  return group == gid || group == 12 || memberships.contains((uint64_t(uid) << 32) | group);
}

// Local Darwin user and group UUIDs carry a network-order id in the last
// four bytes (membership.h compatibility UUIDs). Preserve unknown UUIDs on
// disk without attributing them to an unrelated account.
static bool matches(const Entry& ace, uint32_t uid, uint32_t gid) {
  constexpr uint8_t user[] = {0xff,0xff,0xee,0xee,0xdd,0xdd,0xcc,0xcc,0xbb,0xbb,0xaa,0xaa};
  constexpr uint8_t group[] = {0xab,0xcd,0xef,0xab,0xcd,0xef,0xab,0xcd,0xef,0xab,0xcd,0xef};
  uint32_t id;
  memcpy(&id, ace.guid + 12, sizeof id);
  id = ntohl(id);
  if (!memcmp(ace.guid, user, sizeof user)) return uid == id;
  return !memcmp(ace.guid, group, sizeof group) && in_group(uid, gid, id);
}

uint32_t rights(const FileSec& fs, const struct stat& st, bool effective, uint32_t* resolved) {
  if (resolved) *resolved = 0;
  const auto& cred = proc::cred();
  uint32_t uid = effective ? cred.euid : cred.ruid;
  uint32_t gid = effective ? cred.egid : cred.rgid;
  if (!uid) return (S_ISDIR(st.st_mode) || (st.st_mode & 0111)) ? ~0u : ~kExecute;
  int shift = uid == st.st_uid ? 6 : in_group(uid, gid, st.st_gid) ? 3 : 0;
  uint32_t mode = (st.st_mode >> shift) & 7;
  uint32_t fallback = kReadAttr | kReadSecurity;
  if (mode & 4) fallback |= kRead | kReadXattr;
  if (mode & 2) fallback |= kWrite | kAppend | kWriteXattr | kDeleteChild;
  if (mode & 1) fallback |= kExecute;
  if (uid == st.st_uid) fallback |= kWriteAttr | kWriteSecurity;
  if (fs.count == kNone) return fallback;
  // Each right is decided by the first matching ACE; only undecided
  // rights fall back to the guest's BSD permissions.
  uint32_t decided = 0, granted = 0;
  for (uint32_t i = 0; i < fs.count; ++i) {
    const auto& ace = fs.entries[i];
    if ((ace.flags & kOnly) || !matches(ace, uid, gid)) continue;
    uint32_t bits = ace.rights;
    if (bits & (1u << 21)) bits |= 0x3ffe;
    if (bits & (1u << 22)) bits |= kExecute | kReadAttr | kReadSecurity;
    if (bits & (1u << 23)) bits |= kWrite | kAppend | kWriteAttr | kWriteXattr | kReadSecurity;
    if (bits & (1u << 24)) bits |= kRead | kReadAttr | kReadXattr | kReadSecurity;
    if ((ace.flags & 15) == 1) granted |= bits & ~decided;
    decided |= bits;
  }
  if (resolved) *resolved = decided;
  return granted | (fallback & ~decided);
}

int check(const char* name, int fd, uint32_t required, bool follow) {
  if (!active || !required || proc::cred().euid == 0) return 0;
  if (!name && fd < 0) return d::EBADF_;
  FileSec fs;
  int e = read(fs, name, fd, follow);
  if (e) return e;
  // Leave the normal host checks alone on unlabelled vnodes.
  if (fs.count == kNone) return 0;
  struct stat st;
  int r = fd >= 0 ? fstat(fd, &st) : follow ? stat(name, &st) : lstat(name, &st);
  if (r < 0) return d::err(errno);
  d::apply_guest_mode(st, name, fd, follow);
  return (rights(fs, st, true) & required) == required ? 0 : d::EACCES_;
}

int check_parent(const char* name, uint32_t right) {
  if (proc::cred().euid == 0) return 0;
  const char* slash = strrchr(name, '/');
  if (!slash || slash == name) return 0;
  std::string parent(name, slash);
  return check(parent.c_str(), -1, right | kExecute);
}

int check_delete(const char* name) {
  if (proc::cred().euid == 0) return 0;
  FileSec fs;
  if (int e = read(fs, name, -1, false)) return e;
  if (fs.count != kNone) {
    struct stat st;
    if (lstat(name, &st)) return d::err(errno);
    d::apply_guest_mode(st, name, -1, false);
    uint32_t decided;
    uint32_t granted = rights(fs, st, true, &decided);
    // An explicit DELETE decision on the item wins over DELETE_CHILD
    // on the directory. The latter matters only for an undecided item.
    if (decided & kDelete) return (granted & kDelete) ? 0 : d::EACCES_;
  }
  return check_parent(name, kDeleteChild);
}

int decode(FileSec& out, const void* data, size_t bytes) {
  if (bytes < kHeader || bytes > sizeof out) return d::EINVAL_;
  memcpy(&out, data, bytes);
  if (!valid_header(out) || out.size() != bytes) return d::EINVAL_;
  return validate(out);
}

int copy_in(FileSec& out, uint64_t addr) {
  if (addr == 1) return 0;  // remove the existing ACL
  if (addr > UINT64_MAX - sizeof out || !trap::copy_in(&out, addr, kHeader)) return d::EFAULT_;
  if (!valid_header(out)) return d::EINVAL_;
  if (out.size() > kHeader && !trap::copy_in(out.entries, addr + kHeader, out.size() - kHeader)) return d::EFAULT_;
  return validate(out);
}

int read(FileSec& out, const char* path, int fd, bool follow) {
  ssize_t n = fd >= 0 ? fgetxattr(fd, kAttr, &out, sizeof out)
                      : follow ? getxattr(path, kAttr, &out, sizeof out) : lgetxattr(path, kAttr, &out, sizeof out);
  if (n < 0 && fd >= 0 && errno == EBADF && fcntl(fd, F_GETFD) >= 0) {
    // O_PATH descriptors are held by setattrlist and O_EVTONLY callers.
    char link[48];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    n = getxattr(link, kAttr, &out, sizeof out);
  }
  if (n < 0) {
    if (errno == ENODATA || errno == ENOTSUP || errno == ENOSYS) {
      if (out.count != kNone) out = FileSec{};
      return 0;
    }
    return d::err(errno);
  }
  if (n < static_cast<ssize_t>(kHeader) || !valid_header(out) || out.size() != static_cast<size_t>(n) ||
      validate(out)) return d::EIO_;
  return 0;
}

int stat_extended(const char* path, int fd, bool follow, uint64_t buffer, uint64_t size) {
  if (!size) return 0;
  uint64_t capacity;
  if (!trap::copy_in(&capacity, size, sizeof capacity)) return d::EFAULT_;
  FileSec fs;
  if (int e = read(fs, path, fd, follow)) return e;
  if (fs.count != kNone && proc::cred().euid) {
    if (int e = check(path, fd, kReadSecurity, follow)) return e;
  }
  // XNU advertises the full length but leaves a short buffer untouched.
  uint64_t length = fs.size();
  if (!trap::copy_out(size, &length, sizeof length)) return d::EFAULT_;
  if (buffer && capacity >= length && !trap::copy_out(buffer, &fs, length)) return d::EFAULT_;
  return 0;
}

int write(const FileSec& fs, const char* path, int fd) {
  int r;
  if (fs.count == kNone) {
    r = fd >= 0 ? fremovexattr(fd, kAttr) : removexattr(path, kAttr);
    if (r < 0 && errno == ENODATA) return 0;
  } else {
    r = fd >= 0 ? fsetxattr(fd, kAttr, &fs, fs.size(), 0) : setxattr(path, kAttr, &fs, fs.size(), 0);
  }
  return r ? d::err(errno) : 0;
}

int inherit(const char* name, int fd, bool directory, const FileSec* initial) {
  FileSec child;
  if (initial) memcpy(&child, initial, initial->size());
  const char* slash = strrchr(name, '/');
  if (slash && slash != name && !(child.flags & kNoInherit)) {
    std::string parent(name, slash);
    FileSec fs;
    if (int e = read(fs, parent.c_str(), -1)) return e;
    if (fs.count != kNone) {
      for (uint32_t i = 0; i < fs.count; ++i) {
        Entry entry = fs.entries[i];
        if (!(entry.flags & (directory ? kDirectory : kFile))) continue;
        if (child.count == kNone) child.count = 0;
        if (child.count >= kMax) return d::EINVAL_;
        entry.flags = (entry.flags | kInherited) & ~kOnly;
        if (!directory || (entry.flags & kLimit)) entry.flags &= ~(kDirectory | kFile | kLimit);
        child.entries[child.count++] = entry;
      }
    }
  }
  return child.count == kNone ? 0 : write(child, name, fd);
}

int initial_owner(uint32_t& uid, uint32_t& gid) {
  const auto& cr = proc::cred();
  if (uid == proc::kAuthIdNone || uid == UINT32_MAX) uid = cr.euid;
  if (gid == proc::kAuthIdNone || gid == UINT32_MAX) gid = cr.egid;
  if (cr.euid && (uid != cr.euid || !in_group(cr.euid, cr.egid, gid))) return d::EPERM_;
  return 0;
}

int chmod_extended(const char* path, int fd, uint32_t uid, uint32_t gid, uint32_t mode, uint64_t security) {
  if (path ? d::is_macos_sealed_host_path(path) : d::is_macos_sealed_fd(fd)) return d::EROFS_;
  FileSec fs;
  if (security) {
    if (int e = copy_in(fs, security)) return e;
  }
  struct stat st;
  if ((fd >= 0 ? fstat(fd, &st) : stat(path, &st)) < 0) return d::err(errno);
  d::apply_guest_mode(st, path, fd);
  const auto& cr = proc::cred();
  if (uid == proc::kAuthIdNone || uid == UINT32_MAX) uid = st.st_uid;
  if (gid == proc::kAuthIdNone || gid == UINT32_MAX) gid = st.st_gid;
  if (cr.euid) {
    if (uid != st.st_uid || (gid != st.st_gid && !in_group(cr.euid, cr.egid, gid))) return d::EPERM_;
    if (st.st_uid != cr.euid) {
      FileSec old;
      if (int e = read(old, path, fd)) return e;
      if (!(rights(old, st, true) & kWriteSecurity)) return d::EPERM_;
    }
  }
  const bool change_owner = uid != st.st_uid || gid != st.st_gid;
  if ((security || change_owner) && (d::get_guest_flags(path, fd) & kImmutable)) return d::EPERM_;
  if (security && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
    if (int e = write(fs, path, fd)) return e;
  }
  if (change_owner) {
    if (int e = d::set_owner(path, fd, uid, gid)) return e;
  }
  return mode == UINT32_MAX ? 0 : d::set_guest_mode(path, fd, mode);
}
}  // namespace idroid::acl
