// SPDX-License-Identifier: GPL-3.0-or-later

// Reading the embedded code signature of an arm64 Mach-O (thin or fat) for csops
// (codesign.cpp), apart so that tests/host/codesigntest.cpp can feed it malformed files. Every
// offset and length comes from the file, which the guest may have written: each is checked
// against what was read before it is used.
//
// Layouts (fat header and arch, mach_header_64, LC_CODE_SIGNATURE, CS_SuperBlob, BlobIndex,
// CS_CodeDirectory and the blob magics) as XNU's EXTERNAL_HEADERS/mach-o/{loader,fat}.h and
// osfmk/kern/cs_blobs.h define them.
#pragma once

#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace idroid::trap::codesign_parse {

// No signature is read whole beyond this (a 1 GiB binary's page hashes take 8 MiB).
inline constexpr uint32_t kMaxBytes = 64u << 20;

inline uint32_t be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
inline uint32_t le32(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

// Minimal SHA-256 (FIPS 180-4) for computing CS_OPS_CDHASH from CodeDirectory blobs.
inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
  static constexpr uint32_t kK[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  auto rotr = [](uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); };
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto compress = [&](const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = be32(blk + i * 4);
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  };
  size_t off = 0;
  for (; off + 64 <= len; off += 64) compress(data + off);
  uint8_t tail[128] = {};
  size_t rem = len - off;
  if (rem) memcpy(tail, data + off, rem);
  tail[rem] = 0x80;
  size_t total = (rem < 56) ? 64 : 128;
  uint64_t bits = static_cast<uint64_t>(len) * 8;
  for (int i = 0; i < 8; ++i) tail[total - 1 - i] = static_cast<uint8_t>(bits >> (i * 8));
  compress(tail);
  if (total == 128) compress(tail + 64);
  for (int i = 0; i < 8; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
}

// What csops answers from a signature. The CS_SuperBlob itself is not kept (it holds every page's
// hash): only where it is in the file, for CS_OPS_BLOB to read again.
struct Signature {
  char ident[256];
  char team[64];
  uint64_t slice_offset;
  uint8_t cdhash[20];
  bool has_cdhash;
  uint8_t platform;  // CodeDirectory's platform byte (offset 38), zero for ordinary apps
  uint32_t flags;    // CodeDirectory flags at offset 12 (big endian)
  uint64_t superblob_at;   // file offset of the CS_SuperBlob (0xfade0cc0)
  uint32_t superblob_len;  // 0: none
  uint8_t* ents;           // XML entitlements blob, with its header (malloc)
  uint32_t ents_len;
  uint8_t* der;            // DER entitlements blob, with its header (malloc)
  uint32_t der_len;
};

// Firmware system programs are ad-hoc signed during preparation; their platform
// byte can be empty. Ordinary Data executables must not inherit platform status.
inline bool platform_binary(const char* path, const Signature& s) {
  if (s.platform) return true;
  if (strncmp(path, "/private/", 9) == 0) path += 8;
  if (strncmp(path, "/var/", 5) != 0) return true;
  // Preserve prepared Apple apps and the already supported package runtimes.
  // A missing team alone is insufficient: repackaged apps are often teamless.
  if (s.team[0]) return false;
  if (strncmp(path, "/var/jb/", 8) == 0) return true;
  constexpr char bundle[] = "/var/containers/Bundle/Application/";
  if (strncmp(path, bundle, sizeof(bundle)-1) == 0) {
    const char* entry = path + sizeof(bundle)-1;
    if (strncmp(entry, ".jbroot-", 8) == 0) {
      size_t i = 8;
      for (; i < 24 && entry[i]; ++i)
        if (!((entry[i] >= '0' && entry[i] <= '9') ||
              (entry[i] >= 'a' && entry[i] <= 'f') ||
              (entry[i] >= 'A' && entry[i] <= 'F'))) break;
      if (i == 24 && entry[i] == '/') return true;
    }
    if (strncmp(s.ident, "com.apple.", 10) == 0) return true;
  }
  return false;
}

// Like upstream iDroid's csops model, non-ad-hoc third-party signatures use the
// App Store category as an approximation; no certificate-chain classification
// is performed here. Interface values are XNU's cs_blobs.h categories.
inline uint32_t validation_category(const char* path, const Signature& s) {
  if (platform_binary(path, s)) return 1;
  return (s.flags & 2) ? 3 : 4;
}

inline void release(Signature* s) {
  free(s->ents);
  free(s->der);
  s->ents = s->der = nullptr;
  s->ents_len = s->der_len = 0;
}

inline bool pread_all(int fd, void* buf, size_t len, uint64_t off) {
  auto* dst = static_cast<uint8_t*>(buf);
  for (size_t done = 0; done < len;) {
    ssize_t n = pread(fd, dst + done, len - done, static_cast<off_t>(off + done));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

// A copy of [p, p + n) in out, or nothing when there is no memory for it.
inline void keep(uint8_t** out, uint32_t* out_len, const uint8_t* p, uint32_t n) {
  uint8_t* copy = static_cast<uint8_t*>(malloc(n));
  if (!copy) return;
  memcpy(copy, p, n);
  free(*out);
  *out = copy;
  *out_len = n;
}

// A NUL-terminated string at offset at of a blob of len bytes, cut to fit cap.
inline void copy_string(char* out, size_t cap, const uint8_t* blob, uint32_t len, uint32_t at) {
  size_t n = at < len ? strnlen(reinterpret_cast<const char*>(blob + at), len - at) : 0;
  if (n >= cap) n = cap - 1;
  memcpy(out, blob + at, n);
  out[n] = 0;
}

// Reads the signature of the arm64 slice of the Mach-O at fd into s (zeroed by the caller).
// False when it has no CodeDirectory.
inline bool parse(int fd, Signature* s) {
  uint8_t h[32];
  uint64_t base = 0;
  if (!pread_all(fd, h, 32, 0)) return false;
  if (be32(h) == 0xCAFEBABE) {  // fat: the arm64 slice, arm64e (subtype 2) first
    const uint32_t n = be32(h + 4);
    bool found = false;
    for (uint32_t i = 0; i < n && i < 8; ++i) {
      uint8_t a[20];
      if (!pread_all(fd, a, 20, 8 + i * 20)) break;
      if (be32(a) != 0x0100000C) continue;
      base = be32(a + 8);
      found = true;
      if ((be32(a + 4) & 0xff) == 2) break;
    }
    if (!found || !pread_all(fd, h, 32, base)) return false;
  }
  if (le32(h) != 0xFEEDFACF) return false;
  s->slice_offset = base;
  const uint32_t ncmds = le32(h + 16), sizeofcmds = le32(h + 20);
  if (sizeofcmds > kMaxBytes) return false;
  uint8_t* cmds = static_cast<uint8_t*>(malloc(sizeofcmds ? sizeofcmds : 1));
  if (!cmds) return false;
  uint32_t dataoff = 0, datasize = 0;
  if (pread_all(fd, cmds, sizeofcmds, base + 32)) {
    for (uint32_t i = 0, off = 0; i < ncmds && sizeofcmds - off >= 8; ++i) {
      const uint32_t cmd = le32(cmds + off), size = le32(cmds + off + 4);
      if (size < 8 || size > sizeofcmds - off) break;
      if (cmd == 0x1d && size >= 16) {  // LC_CODE_SIGNATURE
        dataoff = le32(cmds + off + 8);
        datasize = le32(cmds + off + 12);
      }
      off += size;
    }
  }
  free(cmds);
  if (datasize < 12 || datasize > kMaxBytes) return false;
  uint8_t* blob = static_cast<uint8_t*>(malloc(datasize));
  if (!blob) return false;
  bool ok = false;
  if (pread_all(fd, blob, datasize, base + dataoff) && be32(blob) == 0xfade0cc0) {
    const uint32_t len = be32(blob + 4);
    if (len >= 12 && len <= datasize) {
      s->superblob_at = base + dataoff;
      s->superblob_len = len;
    }
    uint32_t count = be32(blob + 8);
    if (count > (datasize - 12) / 8) count = (datasize - 12) / 8;
    for (uint32_t k = 0; k < count; ++k) {
      const uint32_t type = be32(blob + 12 + k * 8), at = be32(blob + 16 + k * 8);
      if (at > datasize - 8) continue;
      const uint8_t* b = blob + at;
      const uint32_t magic = be32(b), blen = be32(b + 4);
      if (blen < 8 || blen > datasize - at) continue;
      if (magic == 0xfade0c02 && (type == 0 || (type >= 0x1000 && type < 0x1005))) {
        if (type == 0 && blen >= 24) {  // identOffset at 20, teamOffset at 48 from version 0x20200
          s->flags = be32(b + 12);
          if (blen > 38) s->platform = b[38];
          copy_string(s->ident, sizeof s->ident, b, blen, be32(b + 20));
          if (be32(b + 8) >= 0x20200 && blen >= 52 && be32(b + 48))
            copy_string(s->team, sizeof s->team, b, blen, be32(b + 48));
          ok = true;
        }
        if (blen > 37 && b[37] == 2 && !s->has_cdhash) {  // the first SHA-256 CodeDirectory
          uint8_t digest[32];
          sha256(b, blen, digest);
          memcpy(s->cdhash, digest, 20);
          s->has_cdhash = true;
        }
      } else if (magic == 0xfade7171) {
        keep(&s->ents, &s->ents_len, b, blen);
      } else if (magic == 0xfade7172) {
        keep(&s->der, &s->der_len, b, blen);
      }
    }
  }
  free(blob);
  return ok;
}

// The CS_SuperBlob parse() found, read again from fd (malloc; the caller frees it). Null when
// it cannot be read or is no longer there.
inline uint8_t* read_superblob(int fd, const Signature& s) {
  if (fd < 0 || s.superblob_len < 12) return nullptr;
  uint8_t* blob = static_cast<uint8_t*>(malloc(s.superblob_len));
  if (blob && (!pread_all(fd, blob, s.superblob_len, s.superblob_at) || be32(blob) != 0xfade0cc0 ||
               be32(blob + 4) != s.superblob_len)) {
    free(blob);
    blob = nullptr;
  }
  return blob;
}

}  // namespace idroid::trap::codesign_parse
