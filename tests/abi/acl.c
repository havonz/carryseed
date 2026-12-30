// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin's native filesec (SDK sys/kauth.h): 44-byte header, then
// 24-byte entries. The ACL is optional, including on an otherwise valid file.
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <uuid/uuid.h>

#include "abi.h"

static acl_t rule(acl_tag_t tag, acl_perm_t perm, unsigned flags) {
  acl_t acl = acl_init(1);
  acl_entry_t entry;
  acl_permset_t perms;
  acl_flagset_t attrs;
  uuid_t everyone;
  uuid_parse("ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000000C", everyone);
  if (!acl || acl_create_entry(&acl, &entry) || acl_set_tag_type(entry, tag) ||
      acl_set_qualifier(entry, everyone) || acl_get_permset(entry, &perms) ||
      acl_add_perm(perms, perm) || acl_get_flagset_np(entry, &attrs)) exit(2);
  for (unsigned bit = ACL_ENTRY_FILE_INHERIT; bit <= ACL_ENTRY_ONLY_INHERIT; bit <<= 1)
    if ((flags & bit) && acl_add_flag_np(attrs, (acl_flag_t)bit)) exit(3);
  return acl;
}

static void report(const char* key, acl_t acl) {
  unsigned native[32] = {};
  if (!acl) {
    REC(key, "none");
    return;
  }
  ssize_t bytes = acl_copy_ext_native(native, acl, sizeof native);
  REC(key, "%zd bytes count %u first %x/%x second %x/%x", bytes, native[9],
      native[15], native[16], native[21], native[22]);
  acl_free(acl);
}

static void access_as_owner(void) {
  // The VM launches command-line tests as root. Exercise ACL decisions
  // on a file owned by a normal account, as on the Mac.
  if (getuid() == 0 && (setgid(501) || setuid(501))) _exit(1);
  char path[] = "/tmp/acl-owner.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) _exit(2);
  acl_t deny = rule(ACL_EXTENDED_DENY, ACL_WRITE_DATA, 0);
  if (acl_set_fd(fd, deny)) _exit(3);
  int writefd = open(path, O_WRONLY);
  int appendfd = open(path, O_WRONLY | O_APPEND);
  REC("deny write", "access=%d open=%d append=%d", access(path, W_OK), writefd >= 0, appendfd >= 0);
  if (writefd >= 0) close(writefd);
  if (appendfd >= 0) close(appendfd);
  acl_t allow = rule(ACL_EXTENDED_ALLOW, ACL_READ_DATA, 0);
  if (fchmod(fd, 0) || acl_set_fd(fd, allow)) _exit(4);
  int readfd = open(path, O_RDONLY);
  REC("allow read", "access=%d open=%d", access(path, R_OK), readfd >= 0);
  if (readfd >= 0) close(readfd);
  acl_free(allow);
  acl_free(deny);
  close(fd);
  unlink(path);
}

int main(void) {
  abi_child("unprivileged owner", access_as_owner);
  char dir[1024];
  const char* temp = getenv("TMPDIR");
  snprintf(dir, sizeof dir, "%s/abi-acl.XXXXXX", temp && *temp ? temp : "/tmp");
  if (!mkdtemp(dir) || chdir(dir)) return 1;
  int fd = open("source", O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0 || mkdir("dir", 0700)) return 1;
  acl_t file = rule(ACL_EXTENDED_DENY, ACL_EXECUTE, 0);
  acl_t parent = rule(ACL_EXTENDED_DENY, ACL_WRITE_EXTATTRIBUTES,
                      ACL_ENTRY_FILE_INHERIT | ACL_ENTRY_DIRECTORY_INHERIT | ACL_ENTRY_ONLY_INHERIT);
  report("initial", acl_get_fd(fd));
  int r = acl_set_fd(fd, file);
  REC("set by fd", "r=%d errno=%d", r, r ? errno : 0);
  report("read by path", acl_get_file("source", ACL_TYPE_EXTENDED));
  report("read by link", acl_get_link_np("source", ACL_TYPE_EXTENDED));

  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_EXTENDED_SECURITY};
  struct { unsigned size; attrreference_t ref; unsigned data[48]; } buf = {};
  r = getattrlist("source", &al, &buf, sizeof buf, FSOPT_NOFOLLOW);
  REC("getattrlist", "r=%d length=%u offset=%d bytes=%u", r, buf.size, buf.ref.attr_dataoffset, buf.ref.attr_length);
  int second = open("second", O_CREAT | O_EXCL | O_RDWR, 0600);
  r = fsetattrlist(second, &al, &buf.ref, sizeof buf.ref + buf.ref.attr_length, 0);
  REC("fsetattrlist", "r=%d errno=%d", r, r ? errno : 0);
  report("read after fsetattrlist", acl_get_fd(second));
  close(second);
  unlink("second");

  if (acl_set_file("dir", ACL_TYPE_EXTENDED, parent)) return 1;
  report("parent", acl_get_file("dir", ACL_TYPE_EXTENDED));
  if (mkdir("dir/child", 0700)) return 1;
  report("subdirectory", acl_get_file("dir/child", ACL_TYPE_EXTENDED));
  int grandchild = open("dir/child/file", O_CREAT | O_RDWR, 0600);
  report("grandchild", acl_get_fd(grandchild));
  close(grandchild);
  // A recursive copy can open directories with O_SYMLINK. It must see
  // the real contents, including when requesting extended security.
  int directory = open("dir/child", O_RDONLY | O_SYMLINK);
  struct attrlist bulk = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                          .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE |
                                        ATTR_CMN_EXTENDED_SECURITY};
  unsigned rec[256] = {};
  r = getattrlistbulk(directory, &bulk, rec, sizeof rec, 0);
  REC("bulk enumeration on O_SYMLINK", "entries=%d errno=%d", r, r < 0 ? errno : 0);
  close(directory);

  filesec_t sec = filesec_init();
  mode_t mode = 0600;
  filesec_set_property(sec, FILESEC_MODE, &mode);
  filesec_set_property(sec, FILESEC_ACL, &file);
  int created = openx_np("dir/new", O_RDWR | O_CREAT | O_EXCL, sec);
  report("explicit and inherited", acl_get_fd(created));
  close(created);
  filesec_free(sec);
  r = clonefile("source", "dir/normal", 0);
  REC("clone", "r=%d errno=%d", r, r ? errno : 0);
  report("clone inherits", acl_get_file("dir/normal", ACL_TYPE_EXTENDED));
  r = clonefile("source", "dir/withacl", 4 /* CLONE_ACL */);
  REC("clone with ACL", "r=%d errno=%d", r, r ? errno : 0);
  report("clone preserves and inherits", acl_get_file("dir/withacl", ACL_TYPE_EXTENDED));
  // An existing leaf in a cloned tree and a newly created leaf under
  // the same directory do not necessarily get the same inherited rules.
  if (mkdir("bundle", 0700)) return 1;
  int item = open("bundle/item", O_CREAT | O_RDWR, 0600);
  if (item < 0 || acl_set_fd(item, file)) return 1;
  close(item);
  acl_t top = rule(ACL_EXTENDED_ALLOW, ACL_READ_SECURITY, 0);
  if (acl_set_file("bundle", ACL_TYPE_EXTENDED, top)) return 1;
  acl_free(top);
  r = clonefile("bundle", "dir/bundle", CLONE_ACL);
  REC("clone tree", "r=%d errno=%d", r, r ? errno : 0);
  report("cloned directory", acl_get_file("dir/bundle", ACL_TYPE_EXTENDED));
  report("existing leaf", acl_get_file("dir/bundle/item", ACL_TYPE_EXTENDED));
  int fresh = open("dir/bundle/fresh", O_CREAT | O_RDWR, 0600);
  if (fresh < 0) return 1;
  report("fresh leaf", acl_get_fd(fresh));
  close(fresh);
  unlink("dir/bundle/fresh");
  unlink("dir/bundle/item");
  rmdir("dir/bundle");
  unlink("bundle/item");
  rmdir("bundle");

  rename("source", "dir/moved");
  report("rename preserves", acl_get_file("dir/moved", ACL_TYPE_EXTENDED));
  unlink("dir/moved");
  report("unlinked fd", acl_get_fd(fd));
  acl_t empty = acl_init(0);
  r = acl_set_fd(fd, empty);
  REC("clear by fd", "r=%d errno=%d", r, r ? errno : 0);
  report("after clear", acl_get_fd(fd));
  acl_free(empty);
  acl_free(parent);
  acl_free(file);
  close(fd);
  unlink("dir/new");
  unlink("dir/withacl");
  unlink("dir/normal");
  unlink("dir/child/file");
  rmdir("dir/child");
  rmdir("dir");
  chdir("/");
  rmdir(dir);
  ABI_END();
  return 0;
}
