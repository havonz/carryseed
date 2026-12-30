// SPDX-License-Identifier: GPL-3.0-or-later

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <uuid/uuid.h>

#include "abi.h"

static void denied_child(void) {
  if (!getuid() && (setgid(501) || setuid(501))) _exit(1);
  char dir[] = "/tmp/clone-denied.XXXXXX";
  if (!mkdtemp(dir) || chdir(dir) || mkdir("src", 0700) || mkdir("src/sub", 0700)) _exit(2);
  int fd = open("src/sub/data", O_CREAT | O_RDWR, 0600);
  acl_t acl = acl_init(1);
  acl_entry_t entry;
  acl_permset_t perms;
  uuid_t everyone;
  uuid_parse("ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000000C", everyone);
  if (fd < 0 || !acl || acl_create_entry(&acl, &entry) || acl_set_tag_type(entry, ACL_EXTENDED_DENY) ||
      acl_set_qualifier(entry, everyone) || acl_get_permset(entry, &perms) ||
      acl_add_perm(perms, ACL_READ_DATA) || acl_set_fd(fd, acl)) _exit(3);
  acl_free(acl);
  close(fd);
  // The parent has already been copied when a descendant refuses access.
  int r = clonefile("src", "dst", 0);
  int error = r ? errno : 0;
  DIR* here = opendir(".");
  if (!here) _exit(4);
  int extra = 0;
  struct dirent* de;
  while ((de = readdir(here))) {
    if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..") && strcmp(de->d_name, "src")) ++extra;
  }
  closedir(here);
  REC("denied child", "r=%d errno=%d extra=%d", r, error, extra);
  unlink("src/sub/data");
  rmdir("src/sub");
  rmdir("src");
  chdir("/");
  rmdir(dir);
}

int main(void) {
  abi_child("unprivileged clone", denied_child);
  char dir[] = "/tmp/clone-metadata.XXXXXX";
  if (!mkdtemp(dir) || chdir(dir) || mkdir("src", 0700)) return 1;
  int fd = open("src/file", O_CREAT | O_RDWR, 0600);
  struct timeval times[2] = {{1600000001, 0}, {1600000002, 0}};
  if (fd < 0 || write(fd, "abc", 3) != 3 || fsetxattr(fd, "test.clone", "tag", 3, 0, 0) ||
      fchmod(fd, 06755) || futimes(fd, times) || symlink("file", "src/ref")) return 1;
  int r = clonefile("src", "dst", 0);
  REC("tree", "r=%d errno=%d", r, r ? errno : 0);
  struct stat st = {};
  char data[4] = {}, tag[4] = {};
  int copy = open("dst/file", O_RDWR);
  int got = fstat(copy, &st);
  ssize_t size = fgetxattr(copy, "test.clone", tag, sizeof tag, 0, 0);
  REC("metadata", "stat=%d mode=%o mtime=%d attr=%d", got, st.st_mode & 07777,
      st.st_mtime == times[1].tv_sec, size == 3 && !memcmp(tag, "tag", 3));
  r = clonefile("src", "dst", 0);
  REC("exists", "r=%d errno=%d", r, r ? errno : 0);
  int separate = write(copy, "xyz", 3) == 3 && pread(fd, data, 3, 0) == 3 && !memcmp(data, "abc", 3);
  REC("independent writes", "%d", separate);
  close(copy);
  close(fd);
  r = clonefile("src/ref", "ref", CLONE_NOFOLLOW);
  char link[8] = {};
  REC("symlink", "r=%d length=%zd", r, readlink("ref", link, sizeof link));
  r = clonefile("src/ref", "blocked", CLONE_NOFOLLOW_ANY);
  REC("no links", "r=%d errno=%d", r, r ? errno : 0);
  r = clonefile("src/file", "invalid", 0x80000000u);
  REC("invalid flags", "r=%d errno=%d", r, r ? errno : 0);
  unlink("ref");
  unlink("dst/ref");
  unlink("dst/file");
  rmdir("dst");
  unlink("src/ref");
  unlink("src/file");
  rmdir("src");
  chdir("/");
  rmdir(dir);
  ABI_END();
  return 0;
}
