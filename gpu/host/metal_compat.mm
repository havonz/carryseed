// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <CommonCrypto/CommonDigest.h>
#include <libkern/OSByteOrder.h>
#include <array>
#include <cstring>
#include <map>

// iOS 27 emits AIR 2.9 even for shaders which use only the instructions available in 2.8.
// Metal on macOS 26 checks the container when loading, then the LLVM target when compiling.
// Only translate a private copy at the Metal boundary, after the guest library cache lookup.
namespace {
// The function specializer reads !air.version and !air.language_version. Change the
// references in those tuples, never integer constants shared with the shader itself.
// The LLVM 32023 writer uses a four-bit record ID and VBR6 fields in this block.
bool retarget_metadata(uint8_t* bytes, size_t size, bool metal41) {
  constexpr unsigned node = 3 | (3 << 4);
  constexpr unsigned tuple = node | (3 << 10);
  for (size_t i = 0; i + 96 <= size; ++i) {
    auto* p = bytes + i;
    const uint32_t word = OSReadLittleInt32(p, 0);
    for (unsigned shift : {0u, 2u, 4u, 6u}) {
      if (((word >> shift) & 0xffff) != tuple) continue;
      size_t bit = shift;
      auto read = [&](unsigned width) {
        unsigned v = (OSReadLittleInt32(p, bit / 8) >> (bit % 8)) & ((1u << width) - 1);
        bit += width;
        return v;
      };
      auto ref = [&]() {
        unsigned value = 0;
        for (unsigned k = 0; k < 15; k += 5) {
          const unsigned field = read(6);
          value |= (field & 31) << k;
          if (field < 32) return value;
        }
        return 0u;
      };
      // Regular modules start with SDK Version, wchar_size and frame-pointer.
      // Linked Core Image modules put the six resource limits ahead of them.
      unsigned flags[9][2];
      unsigned n = 0;
      for (; n < 9; ++n) {
        if (read(16) != tuple) break;
        flags[n][0] = ref();
        if (ref() != n + 1) break;
        flags[n][1] = ref();
      }
      if (n != 9) continue;
      const unsigned base = flags[0][0];
      const bool linked = flags[1][0] == base;
      const unsigned two = linked ? flags[8][1] : base;
      const unsigned eight = flags[linked ? 4 : 7][1];
      const unsigned wchar = linked ? (flags[6][0] == two ? 7 : 6) : 1;
      const unsigned one = flags[wchar][0], four = flags[wchar][1];
      if (!base || base > 32757 || eight != base + (linked ? 3 : 7) ||
          two != (linked ? base + (wchar == 7 ? 5 : 7) : base) ||
          four != one + 1 || one != base + (linked ? (wchar == 7 ? 7 : 5) : 2)) continue;
      if (!linked && (read(16) != (node | (1 << 10)) || ref() != 10)) continue;
      if (read(16) != tuple || ref() != two) continue;
      const size_t airMinor = bit;
      const unsigned nine = ref(), zero = ref();
      if (nine != base + 9 || zero != base + 10) continue;

      // Preserve every VBR field width so the metadata index remains valid.
      auto replace = [&](size_t at, unsigned from, unsigned to) {
        const unsigned diff = from ^ to;
        const unsigned encoded = (diff & 31) | ((diff & 992) << 1) | ((diff >> 10) << 12);
        const size_t index = at / 8;
        OSWriteLittleInt32(p, index, OSReadLittleInt32(p, index) ^ (encoded << (at % 8)));
      };
      replace(airMinor, nine, eight);
      if (!metal41) return true;
      // Linked modules may have their source records between the two tuples.
      for (size_t at = bit; at / 8 + 16 <= size - i; at += 2) {
        bit = at;
        if (read(16) != (node | (4 << 10))) continue;
        const unsigned metal = ref();
        if (!metal || metal >= base || (!linked && metal != 11)) continue;
        const size_t majorBit = bit;
        if (ref() != four) continue;
        const size_t minorBit = bit;
        if (ref() != one || ref() != zero) continue;
        // If the zero reference needs an extra VBR group, 4.0 would move
        // subsequent records. 2.1 fits and the 26 specializer accepts it.
        if ((one < 32 && zero >= 32) || (one < 1024 && zero >= 1024))
          replace(majorBit, four, two);
        else
          replace(minorBit, one, zero);
        return true;
      }
      return false;
    }
  }
  return false;
}

bool retarget_air(uint8_t* bytes, size_t size, bool metal41) {
  constexpr char target[] = "air64_v29-apple-ios27.";
  constexpr size_t prefix = sizeof(target) - 1;
  auto* triple = static_cast<uint8_t*>(memmem(bytes, size, target, prefix));
  if (!triple || size - (triple - bytes) < prefix + 3) return false;

  // LLVM's MODULE_CODE_TRIPLE in these AIR files starts after a three-bit record ID.
  // The code, string length and characters are VBR6 fields. Each ASCII character here
  // takes two groups. Re-encode just the prefix so the patch level stays intact.
  std::array<uint8_t, (3 + 12 + 12 * prefix) / 8> encoded{};
  size_t bit = 3;
  auto put = [&](unsigned v) {
    for (unsigned i = 0; i < 6; ++i, ++bit)
      if (bit / 8 < encoded.size()) encoded[bit / 8] |= ((v >> i) & 1) << (bit % 8);
  };
  put(2);
  put(prefix + 3);
  for (size_t i = 0; i < prefix; ++i) {
    put(32 | (target[i] & 31));
    put(target[i] >> 5);
  }
  auto* record = static_cast<uint8_t*>(memmem(bytes, size, encoded.data() + 1, encoded.size() - 1));
  if (!record || record == bytes || (record[-1] & 0xf8) != encoded[0]) return false;
  if (!retarget_metadata(bytes, size, metal41)) return false;
  for (size_t i : {size_t(8), size_t(20)}) {
    const size_t low = 3 + 12 + i * 12;
    record[low / 8 - 1] &= ~(1u << (low % 8));
    triple[i]--;
  }
  return true;
}

bool retarget_library(uint8_t* data, size_t size) {
  if (size < 92 || size > UINT32_MAX || memcmp(data, "MTLB", 4) ||
      OSReadLittleInt64(data, 16) != size || OSReadLittleInt16(data, 6) != 2 || OSReadLittleInt16(data, 8) != 9) return false;
  const size_t list = OSReadLittleInt64(data, 24), length = OSReadLittleInt64(data, 32);
  const size_t code = OSReadLittleInt64(data, 72), codeLength = OSReadLittleInt64(data, 80);
  if (list < 88 || list > size - 4 || length > size - list - 4 ||
      code < list + 4 + length || code > size || codeLength > size - code) return false;
  const size_t end = list + 4 + length;
  size_t pos = list + 4;
  // Multiple entry points can share one AIR module. Only touch each range once.
  std::map<size_t, std::pair<size_t, uint8_t*>> translated;
  for (uint32_t count = OSReadLittleInt32(data, list); count; --count) {
    if (end - pos < 8) return false;
    const size_t entry = OSReadLittleInt32(data, pos);
    if (entry < 8 || entry > end - pos) return false;
    size_t tag = pos + 4;
    pos += entry;
    uint8_t *version = nullptr, *hash = nullptr;
    size_t offset = SIZE_MAX, bytes = 0;
    while (tag + 4 <= pos && memcmp(data + tag, "ENDT", 4)) {
      if (tag + 6 > pos) return false;
      auto* value = data + tag + 6;
      const size_t len = OSReadLittleInt16(data, tag + 4);
      if (len > pos - tag - 6) return false;
      if (len == 8 && !memcmp(data + tag, "VERS", 4)) version = value;
      if (len == 8 && !memcmp(data + tag, "MDSZ", 4)) bytes = OSReadLittleInt64(value, 0);
      if (len == 24 && !memcmp(data + tag, "OFFT", 4)) offset = OSReadLittleInt64(value, 16);
      if (len == 32 && !memcmp(data + tag, "HASH", 4)) hash = value;
      tag += 6 + len;
    }
    if (tag + 4 > pos || !version || !hash || offset > codeLength || !bytes || bytes > codeLength - offset)
      return false;
    if (OSReadLittleInt16(version, 0) != 2 || OSReadLittleInt16(version, 2) != 9) continue;
    version[2] = 8;
    const bool metal41 = OSReadLittleInt16(version, 4) == 4 && OSReadLittleInt16(version, 6) == 1;
    if (metal41) version[6] = 0;
    auto next = translated.lower_bound(offset);
    if (next != translated.end() && next->first == offset) {
      if (next->second.first != bytes) return false;
      memcpy(hash, next->second.second, CC_SHA256_DIGEST_LENGTH);
      continue;
    }
    if (next != translated.end() && next->first < offset + bytes) return false;
    if (next != translated.begin() && std::prev(next)->first + std::prev(next)->second.first > offset)
      return false;
    auto* air = data + code + offset;
    if (!retarget_air(air, bytes, metal41)) return false;
    // Metal's pipeline cache must distinguish the re-targeted code from the original.
    CC_SHA256(air, static_cast<CC_LONG>(bytes), hash);
    translated.emplace_hint(next, offset, std::make_pair(bytes, hash));
  }
  if (translated.empty() || pos != end) return false;
  data[8] = 8;
  return true;
}

typedef id<MTLLibrary> (*NewLibrary)(id, SEL, dispatch_data_t, NSError* __autoreleasing*)
    __attribute__((ns_returns_retained));
NewLibrary original;
__attribute__((ns_returns_retained))
id<MTLLibrary> compatible_library(id self, SEL sel, dispatch_data_t data, NSError* __autoreleasing* error) {
  if (!data) return original(self, sel, data, error);
  const void* bytes;
  size_t size;
  __attribute__((objc_precise_lifetime)) dispatch_data_t mapped = dispatch_data_create_map(data, &bytes, &size);
  if (mapped && size >= 92 && size <= UINT32_MAX && !memcmp(bytes, "MTLB", 4) && OSReadLittleInt16(bytes, 8) == 9) {
    auto* copy = static_cast<uint8_t*>(malloc(size));
    if (copy) {
      memcpy(copy, bytes, size);
      if (retarget_library(copy, size)) {
        data = dispatch_data_create(copy, size, nullptr, DISPATCH_DATA_DESTRUCTOR_FREE);
      } else {
        fprintf(stderr, "gpu-host: unrecognized AIR 2.9 library (%zu bytes)\n", size);
        free(copy);
      }
    }
  }
  id<MTLLibrary> result = original(self, sel, data, error);
  if (!result && error) NSLog(@"gpu-host: Metal library: %@", *error);
  return result;
}
}  // namespace

void install_metal_compatibility() {
  if (@available(macOS 27.0, *)) return;
  @autoreleasepool {
    // Scope the adapter to gpu-host's concrete device class, even for an inherited method.
    Class cls = object_getClass(MTLCreateSystemDefaultDevice());
    SEL sel = @selector(newLibraryWithData:error:);
    Method method = class_getInstanceMethod(cls, sel);
    if (!method) return;
    original = reinterpret_cast<NewLibrary>(method_getImplementation(method));
    class_replaceMethod(cls, sel, reinterpret_cast<IMP>(compatible_library), method_getTypeEncoding(method));
  }
}
