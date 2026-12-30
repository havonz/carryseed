// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the code signature reader for csops (kernel/codesign_parse.h): a signature's
// identifier, team, entitlements and CDHash from a thin and a fat arm64 Mach-O, the superblob
// read again on demand, and malformed signatures (counts, offsets and lengths that point
// outside what was read) answered without reading past it.
//   scripts/test-host.sh
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../kernel/codesign_parse.h"

namespace cs = idroid::trap::codesign_parse;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

using Bytes = std::vector<uint8_t>;

static void put_be32(Bytes& b, size_t at, uint32_t v) {
  for (int i = 0; i < 4; ++i) b[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}
static void put_le32(Bytes& b, size_t at, uint32_t v) { memcpy(&b[at], &v, 4); }

// A CodeDirectory of version 0x20400 (88 bytes of header) with its identifier and team after it.
static Bytes code_directory(const char* ident, const char* team, uint8_t hash_type) {
  Bytes cd(88);
  const uint32_t ident_at = 88, team_at = ident_at + static_cast<uint32_t>(strlen(ident)) + 1;
  cd.insert(cd.end(), ident, ident + strlen(ident) + 1);
  cd.insert(cd.end(), team, team + strlen(team) + 1);
  put_be32(cd, 0, 0xfade0c02);
  put_be32(cd, 4, static_cast<uint32_t>(cd.size()));
  put_be32(cd, 8, 0x20400);
  put_be32(cd, 20, ident_at);
  cd[36] = 32;
  cd[37] = hash_type;
  put_be32(cd, 48, team_at);
  return cd;
}

static Bytes blob(uint32_t magic, const char* payload) {
  Bytes b(8);
  b.insert(b.end(), payload, payload + strlen(payload));
  put_be32(b, 0, magic);
  put_be32(b, 4, static_cast<uint32_t>(b.size()));
  return b;
}

// A CS_SuperBlob of (type, blob) entries.
static Bytes superblob(const std::vector<std::pair<uint32_t, Bytes>>& entries) {
  Bytes sb(12 + 8 * entries.size());
  put_be32(sb, 0, 0xfade0cc0);
  put_be32(sb, 8, static_cast<uint32_t>(entries.size()));
  for (size_t i = 0; i < entries.size(); ++i) {
    put_be32(sb, 12 + 8 * i, entries[i].first);
    put_be32(sb, 16 + 8 * i, static_cast<uint32_t>(sb.size()));
    sb.insert(sb.end(), entries[i].second.begin(), entries[i].second.end());
  }
  put_be32(sb, 4, static_cast<uint32_t>(sb.size()));
  return sb;
}

// A thin arm64e Mach-O whose only load command is LC_CODE_SIGNATURE for sig at 0x4000.
static Bytes macho(const Bytes& sig) {
  Bytes m(0x4000, 0);
  put_le32(m, 0, 0xFEEDFACF);
  put_le32(m, 4, 0x0100000C);
  put_le32(m, 8, 2);
  put_le32(m, 12, 2);
  put_le32(m, 16, 1);
  put_le32(m, 20, 16);
  put_le32(m, 32, 0x1d);
  put_le32(m, 36, 16);
  put_le32(m, 40, 0x4000);
  put_le32(m, 44, static_cast<uint32_t>(sig.size()));
  m.insert(m.end(), sig.begin(), sig.end());
  return m;
}

static std::string g_dir;

static int file_with(const Bytes& b) {
  static int n;
  std::string path = g_dir + "/bin" + std::to_string(n++);
  int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0 || write(fd, b.data(), b.size()) != static_cast<ssize_t>(b.size())) {
    perror(path.c_str());
    exit(1);
  }
  return fd;
}

static bool parse(const Bytes& b, cs::Signature* s) {
  *s = {};
  int fd = file_with(b);
  bool ok = cs::parse(fd, s);
  close(fd);
  return ok;
}

int main() {
  // A phone's shell has no /tmp (as in the other host tests).
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char tmpl[512];
  snprintf(tmpl, sizeof tmpl, "%s/codesigntest.XXXXXX", tmp);
  if (!mkdtemp(tmpl)) {
    perror("mkdtemp");
    return 2;
  }
  g_dir = tmpl;

  {
    Bytes platform = code_directory("com.example.platform", "", 2);
    platform[38] = 2;
    put_be32(platform, 12, 0x10003);
    const Bytes image = macho(superblob({{0, platform}}));
    cs::Signature signature{};
    check(parse(image, &signature) && signature.platform == 2 && signature.flags == 0x10003, "CodeDirectory platform marker and flags");
    cs::release(&signature);
  }
  {
    cs::Signature signature{};
    const char* app = "/var/containers/Bundle/Application/UUID/App.app/App";
    check(!cs::platform_binary(app, signature), "teamless Data app is not a platform binary");
    check(!cs::platform_binary("/private/var/mobile/helper", signature), "private Data path has ordinary status");
    check(cs::platform_binary("/sbin/launchd", signature), "prepared firmware keeps platform status");
    check(cs::platform_binary("/var/jb/usr/bin/tool", signature), "rootless package runtime keeps platform status");
    check(cs::platform_binary("/private/var/containers/Bundle/Application/.jbroot-123456789abcdef0/usr/bin/tool", signature), "RootHide package runtime keeps platform status");
    check(!cs::platform_binary("/var/containers/Bundle/Application/.jbroot-short/tool", signature), "ordinary container name is not a package root");
    strcpy(signature.ident, "com.apple.Preferences");
    check(cs::platform_binary(app, signature), "migrated Apple application keeps platform status");
    strcpy(signature.ident, "com.example.app");
    signature.flags = 2;
    check(cs::validation_category(app, signature) == 3, "ad hoc app has development category");
    signature.flags = 0;
    check(cs::validation_category(app, signature) == 4, "non-ad-hoc app has app category");
    signature.platform = 2;
    check(cs::platform_binary(app, signature) && cs::validation_category(app, signature) == 1,
          "recorded platform marker keeps matching category");
  }
  const Bytes cd = code_directory("com.example.tool", "TEAM123456", 2);
  const Bytes ents = blob(0xfade7171, "<plist><dict><key>a</key><true/></dict></plist>");
  const Bytes der = blob(0xfade7172, "\x70\x03\x02\x01\x01");
  const Bytes sb = superblob({{0, cd}, {5, ents}, {7, der}});
  const Bytes thin = macho(sb);
  uint8_t digest[32];
  cs::sha256(cd.data(), cd.size(), digest);

  {
    cs::Signature s;
    check(parse(thin, &s), "thin: parsed");
    check(!strcmp(s.ident, "com.example.tool") && !strcmp(s.team, "TEAM123456"), "thin: identifier and team");
    check(!s.platform, "thin: ordinary CodeDirectory has no platform marker");
    check(s.has_cdhash && !memcmp(s.cdhash, digest, 20), "thin: CDHash is the SHA-256 CodeDirectory's");
    check(s.ents_len == ents.size() && !memcmp(s.ents, ents.data(), ents.size()), "thin: XML entitlements");
    check(s.der_len == der.size() && !memcmp(s.der, der.data(), der.size()), "thin: DER entitlements");
    check(s.slice_offset == 0 && s.superblob_at == 0x4000 && s.superblob_len == sb.size(), "thin: where the superblob is");
    int fd = file_with(thin);
    uint8_t* again = cs::read_superblob(fd, s);
    check(again && !memcmp(again, sb.data(), sb.size()), "thin: superblob read again");
    free(again);
    // The file changed under the signature: the superblob is not what it was.
    uint8_t zero[4] = {};
    if (pwrite(fd, zero, 4, 0x4000) != 4) return 1;
    again = cs::read_superblob(fd, s);
    check(!again, "changed file: no superblob");
    free(again);
    close(fd);
    cs::release(&s);
  }

  {
    // Fat: an x86_64 slice, then the arm64e one at 0x8000.
    Bytes fat(0x8000, 0);
    put_be32(fat, 0, 0xCAFEBABE);
    put_be32(fat, 4, 2);
    put_be32(fat, 8, 0x01000007);
    put_be32(fat, 16, 0x1000);
    put_be32(fat, 28, 0x0100000C);
    put_be32(fat, 32, 2);
    put_be32(fat, 36, 0x8000);
    put_be32(fat, 40, static_cast<uint32_t>(thin.size()));
    fat.insert(fat.end(), thin.begin(), thin.end());
    // In a fat file the signature's offset is from the slice.
    cs::Signature s;
    check(parse(fat, &s) && !strcmp(s.ident, "com.example.tool"), "fat: the arm64e slice's signature");
    check(s.slice_offset == 0x8000 && s.superblob_at == 0x8000 + 0x4000, "fat: slice offset");
    cs::release(&s);
  }

  {
    // Only a SHA-1 CodeDirectory: no CDHash, the rest as before.
    cs::Signature s;
    check(parse(macho(superblob({{0, code_directory("x", "", 1)}})), &s) && !s.has_cdhash &&
              !strcmp(s.ident, "x") && !s.team[0],
          "SHA-1 only: no CDHash");
    cs::release(&s);
  }

  // Malformed signatures: none may be read past.
  struct Case {
    const char* what;
    void (*spoil)(Bytes&);
    bool parses;
  };
  const Case cases[] = {
      {"index count past the blob", [](Bytes& m) { put_be32(m, 0x4000 + 8, 0xFFFFFFFF); }, true},
      {"index offset past the blob", [](Bytes& m) { put_be32(m, 0x4000 + 16, 0xFFFFFFF8); }, false},
      {"blob length past the superblob", [](Bytes& m) { put_be32(m, 0x4000 + 36 + 4, 0xFFFFFFF0); }, false},
      {"identifier offset past the CodeDirectory", [](Bytes& m) { put_be32(m, 0x4000 + 36 + 20, 0x7FFFFFFF); }, true},
      {"sizeofcmds past the file", [](Bytes& m) { put_le32(m, 20, 0xFFFFFFFF); }, false},
      {"cmdsize 0", [](Bytes& m) { put_le32(m, 36, 0); }, false},
      {"signature past the file", [](Bytes& m) { put_le32(m, 44, 0x100000); }, false},
      {"superblob magic", [](Bytes& m) { put_be32(m, 0x4000, 0x12345678); }, false},
      {"no load commands", [](Bytes& m) { put_le32(m, 16, 0); }, false},
  };
  for (const Case& c : cases) {
    Bytes m = thin;
    c.spoil(m);
    cs::Signature s;
    const bool ok = parse(m, &s);
    check(ok == c.parses, c.what);
    cs::release(&s);
  }
  {
    // An identifier with no NUL before the CodeDirectory ends is cut there.
    Bytes c2 = code_directory("abcdef", "", 2);
    c2.resize(88 + 3);
    put_be32(c2, 4, static_cast<uint32_t>(c2.size()));
    cs::Signature s;
    check(parse(macho(superblob({{0, c2}})), &s) && !strcmp(s.ident, "abc"), "identifier without its NUL");
    cs::release(&s);
  }
  {
    // A file shorter than a Mach-O header.
    cs::Signature s;
    check(!parse(Bytes{0xCF, 0xFA}, &s), "short file");
  }

  std::string rm = "rm -rf " + g_dir;
  if (system(rm.c_str()) != 0) return 1;
  if (failures) {
    fprintf(stderr, "codesigntest: %d failed\n", failures);
    return 1;
  }
  printf("codesigntest: all ok\n");
  return 0;
}
