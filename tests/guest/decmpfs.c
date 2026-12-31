// SPDX-License-Identifier: GPL-3.0-or-later
// Only for the guest's uncompressed filesystem. Native APFS can support decmpfs.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/xattr.h>
#include <unistd.h>

int main(void) {
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES};
  struct { uint32_t length; vol_capabilities_attr_t caps; } volume = {0};
  char path[] = "/tmp/decmpfs.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  const char name[] = "com.apple.decmpfs";
  const char payload[] = "plain";
  char buf[sizeof payload];
  int bad = 0;
  if (write(fd, payload, sizeof payload) != sizeof payload) bad++;
  if (getattrlist("/tmp", &al, &volume, sizeof volume, 0) || volume.length != sizeof volume ||
      !(volume.caps.valid[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_DECMPFS_COMPRESSION) ||
      (volume.caps.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_DECMPFS_COMPRESSION)) {
    puts("unexpected volume compression capability");
    bad++;
  }
  if (setxattr(path, name, payload, sizeof payload, 0, 0) != -1 || errno != ENOTSUP) {
    puts("setxattr did not refuse compression");
    bad++;
  }
  if (fsetxattr(fd, name, payload, sizeof payload, 0, 0) != -1 || errno != ENOTSUP) {
    puts("fsetxattr did not refuse compression");
    bad++;
  }
  if (pread(fd, buf, sizeof buf, 0) != sizeof buf || memcmp(buf, payload, sizeof buf)) bad++;
  close(fd);
  unlink(path);
  if (!bad) puts("done");
  return bad != 0;
}
