// SPDX-License-Identifier: GPL-3.0-or-later
// FileProvider writes ACLs with fchmod_extended and reads them back. Layout and
// constants from Darwin sys/kauth.h, sys/attr.h and sys/syscall.h.
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include "abi.h"

extern int __fchmod_extended(int, uid_t, gid_t, int, void*);
extern int __fstat64_extended(int, struct stat*, void*, size_t*);

static void readback(int fd, const char* name) {
  struct stat st;
  unsigned sec[128] = {};
  size_t size = sizeof sec;
  int rc = __fstat64_extended(fd, &st, sec, &size);
  REC(name, "stat=%d size=%zu count=%u rights=%u", rc, size, size ? sec[9] : 0, size >= 68 ? sec[16] : 0);
  struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_EXTENDED_SECURITY};
  unsigned buf[128] = {};
  rc = fgetattrlist(fd, &list, buf, sizeof buf, 0);
  char key[64];
  snprintf(key, sizeof key, "%s attributes", name);
  REC(key, "attr=%d len=%u", rc, buf[2]);
}

int main(void) {
  char path[1024];
  const char* tmp = getenv("TMPDIR");
  snprintf(path, sizeof path, "%s/abi-acl.XXXXXX", tmp && *tmp ? tmp : "/tmp");
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  unlink(path);
  // One permit ACE for read attributes. No file content is shared.
  unsigned sec[17] = {0x012cc16d, [9] = 1, [11] = 1234, [15] = 1, [16] = 128};
  readback(fd, "initial");
  int rc = __fchmod_extended(fd, -101, -101, -1, sec);
  REC("set", "result=%d errno=%d", rc, rc ? errno : 0);
  readback(fd, "present");
  struct stat st;
  size_t size = 44;
  unsigned shortbuf[17] = {};
  rc = __fstat64_extended(fd, &st, shortbuf, &size);
  REC("short", "result=%d errno=%d size=%zu magic=%x", rc, rc ? errno : 0, size, shortbuf[0]);
  sec[9] = 129;
  rc = __fchmod_extended(fd, -101, -101, -1, sec);
  REC("oversize", "result=%d errno=%d", rc, rc ? errno : 0);
  sec[9] = 0;
  __fchmod_extended(fd, -101, -101, -1, sec);
  readback(fd, "empty");
  sec[9] = (unsigned)-1;
  rc = __fchmod_extended(fd, -101, -101, -1, sec);
  REC("remove", "result=%d errno=%d", rc, rc ? errno : 0);
  readback(fd, "removed");
  struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_EXTENDED_SECURITY};
  unsigned attrs[19] = {8, sizeof sec};
  sec[9] = 1;
  memcpy(attrs + 2, sec, sizeof sec);
  rc = fsetattrlist(fd, &list, attrs, sizeof attrs, 0);
  REC("set by attribute", "result=%d errno=%d", rc, rc ? errno : 0);
  readback(fd, "attribute");
  rc = __fchmod_extended(fd, -101, -101, -1, (void*)1);
  REC("sentinel", "result=%d errno=%d", rc, rc ? errno : 0);
  readback(fd, "after sentinel");
  close(fd);
  ABI_END();
  return 0;
}
