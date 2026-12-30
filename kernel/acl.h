// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/stat.h>

namespace idroid::acl {

// Darwin arm64 kauth_filesec and kauth_ace layout (SDK sys/kauth.h,
// sys/acl.h). Keep order, GUIDs and flags that POSIX ACLs cannot represent.
constexpr uint32_t kMagic = 0x012cc16d, kNone = UINT32_MAX, kMax = 128;
constexpr uint32_t kRead = 2, kWrite = 4, kExecute = 8, kDelete = 16, kAppend = 32,
                   kDeleteChild = 64, kReadAttr = 128, kWriteAttr = 256, kReadXattr = 512,
                   kWriteXattr = 1024, kReadSecurity = 2048, kWriteSecurity = 4096, kTakeOwnership = 8192;
struct Entry {
  uint8_t guid[16];
  uint32_t flags, rights;
};

struct FileSec {
  uint32_t magic = kMagic;
  uint8_t owner[16]{}, group[16]{};
  uint32_t count = kNone, flags = 0;
  Entry entries[kMax];

  size_t size() const { return offsetof(FileSec, entries) + (count == kNone ? 0 : count) * sizeof(Entry); }
};
constexpr size_t kHeader = offsetof(FileSec, entries);
static_assert(kHeader == 44 && sizeof(Entry) == 24);

void init_groups();
uint32_t rights(const FileSec& fs, const struct stat& st, bool effective, uint32_t* resolved = nullptr);
int check(const char* path, int fd, uint32_t required, bool follow = true);
int check_parent(const char* path, uint32_t right);
int check_delete(const char* name);
int decode(FileSec& out, const void* data, size_t bytes);
int copy_in(FileSec& out, uint64_t addr);
int read(FileSec& out, const char* path, int fd, bool follow = true);
int stat_extended(const char* path, int fd, bool follow, uint64_t buffer, uint64_t size);
int write(const FileSec& value, const char* path, int fd);
int inherit(const char* path, int fd, bool directory, const FileSec* initial = nullptr);
int initial_owner(uint32_t& uid, uint32_t& gid);
int chmod_extended(const char* path, int fd, uint32_t uid, uint32_t gid, uint32_t mode, uint64_t security);
}  // namespace idroid::acl
