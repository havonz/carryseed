// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

func tlsFixture(t *testing.T, suffix string, instructions ...uint32) (string, string) {
	t.Helper()
	dir := t.TempDir()
	path := filepath.Join(dir, arm64eCache+suffix)
	b := patchCacheFile(0x1000)
	le.PutUint64(b[0xe8:], 0x20000)
	le.PutUint32(b[0x40+28:], 5)
	h := b[0x1000:]
	le.PutUint32(h, machMagic64)
	le.PutUint32(h[4:], cpuTypeArm64)
	le.PutUint32(h[16:], 1)
	le.PutUint32(h[20:], 152)
	le.PutUint32(h[32:], lcSegment64)
	le.PutUint32(h[36:], 152)
	le.PutUint32(h[32+64:], 1)
	section := h[32+72:]
	le.PutUint64(section[32:], 0x10200)
	le.PutUint64(section[40:], uint64(len(instructions)*4))
	le.PutUint32(section[64:], sectInstrPure)
	for i, w := range instructions {
		le.PutUint32(h[0x200+i*4:], w)
	}
	maps, err := plainMappings(b)
	if err != nil {
		t.Fatal(err)
	}
	for _, m := range maps {
		if m.initp&4 == 0 {
			continue
		}
		if err := recordTLSIndex(dir, b, m); err != nil {
			t.Fatal(err)
		}
		rewriteTpidrro(b, m)
	}
	if err := os.WriteFile(path, b, 0600); err != nil {
		t.Fatal(err)
	}
	return dir, path
}

func TestTLSIslandsAndRecovery(t *testing.T) {
	for _, suffix := range []string{"", "_x1"} {
		t.Run(suffix, func(t *testing.T) {
			dir, path := tlsFixture(t, suffix, mrsTpidrro|8, mrsTpidrro|31)
			if err := islandTLS(dir); err != nil {
				t.Fatal(err)
			}
			file := path + tlsIslandSuffix
			code, err := os.ReadFile(file)
			if err != nil {
				t.Fatal(err)
			}
			if le.Uint32(code[0x1fc:]) != tlsCachePatchVersion {
				t.Fatal("missing TLS bridge version")
			}
			at := le.Uint64(code[0x200:])
			off := le.Uint64(code[0x210:])
			if le.Uint32(code[off:]) != 0xd53bd048 || le.Uint32(code[off+4:]) != 0xf9400908 ||
				le.Uint32(code[off+8:]) != branch(at+8, 0x10204) {
				t.Fatal("expected independent thread pointer load and return")
			}
			cache, _ := os.ReadFile(path)
			word := le.Uint32(cache[0x1200:])
			if word != branch(0x10200, at) || le.Uint32(cache[0x1204:]) != insnNop {
				t.Fatal("missing source branch or discard-register NOP")
			}
			if err := islandTLS(dir); err != nil {
				t.Fatal(err)
			}
			again, _ := os.ReadFile(file)
			if !bytes.Equal(code, again) {
				t.Fatal("non-idempotent TLS islands")
			}
			// Simulate interruption after publishing the islands, before the source edit.
			le.PutUint32(cache[0x1200:], movFromX18|8)
			if err := os.WriteFile(path, cache, 0600); err != nil {
				t.Fatal(err)
			}
			journal, _ := json.Marshal(map[string][]islandEdit{filepath.Base(path): {{0x1200, word}}})
			if err := os.WriteFile(file+".pending", journal, 0600); err != nil {
				t.Fatal(err)
			}
			if err := islandTLS(dir); err != nil {
				t.Fatal(err)
			}
			cache, _ = os.ReadFile(path)
			if le.Uint32(cache[0x1200:]) != word {
				t.Fatal("missing recovered edit")
			}
			if _, err := os.Stat(file + ".pending"); !os.IsNotExist(err) {
				t.Fatal("journal remains", err)
			}
		})
	}
}

func TestTLSAvoidsCSSCIslands(t *testing.T) {
	dir, path := tlsFixture(t, "_x1", 0xdac01820, mrsTpidrro|9)
	if err := islandCSSC(dir, false); err != nil {
		t.Fatal(err)
	}
	old, err := os.ReadFile(filepath.Join(dir, islandFile))
	if err != nil {
		t.Fatal(err)
	}
	if err := islandTLS(dir); err != nil {
		t.Fatal(err)
	}
	tls, err := os.ReadFile(path + tlsIslandSuffix)
	if err != nil {
		t.Fatal(err)
	}
	lo, end := le.Uint64(old[0x200:]), le.Uint64(old[0x200:])+le.Uint64(old[0x208:])
	tlsLo, tlsEnd := le.Uint64(tls[0x200:]), le.Uint64(tls[0x200:])+le.Uint64(tls[0x208:])
	if lo < tlsEnd && tlsLo < end {
		t.Fatal("TLS islands overlap existing CSSC code")
	}
	after, _ := os.ReadFile(filepath.Join(dir, islandFile))
	if !bytes.Equal(old, after) {
		t.Fatal("existing CSSC islands changed")
	}
}

func TestTLSAuxiliaryCacheName(t *testing.T) {
	for _, base := range []string{arm64eCache, arm64eCache + "_x1"} {
		name := base + tlsIslandSuffix
		if !cacheFileName.MatchString(name) {
			t.Fatal("auxiliary code must use the established numeric cache filename format")
		}
		if sourceCacheFile(name) {
			t.Fatal("generated code cannot be treated as firmware input")
		}
	}
}

func TestCloneDropsGeneratedTLS(t *testing.T) {
	source, _ := tlsFixture(t, "_x1", mrsTpidrro|8)
	dest := t.TempDir()
	for _, suffix := range []string{tlsIslandSuffix, tlsIslandSuffix + ".pending"} {
		if err := os.WriteFile(filepath.Join(dest, arm64eCache+"_x1"+suffix), []byte("stale"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := cloneCache(source, dest); err != nil {
		t.Fatal(err)
	}
	for _, suffix := range []string{tlsIslandSuffix, tlsIslandSuffix + ".pending"} {
		if _, err := os.Stat(filepath.Join(dest, arm64eCache+"_x1"+suffix)); !os.IsNotExist(err) {
			t.Fatal("stale generated code survived copying raw firmware", err)
		}
	}
}

func TestTLSKeepsOrdinaryRegisterMoves(t *testing.T) {
	dir, path := tlsFixture(t, "", movFromX18|8, mrsTpidrro|9, movFromX18|18)
	if err := islandTLS(dir); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if le.Uint32(b[0x1200:]) != movFromX18|8 || le.Uint32(b[0x1208:]) != movFromX18|18 {
		t.Fatal("ordinary x18 moves were changed")
	}
	if le.Uint32(b[0x1204:]) == movFromX18|9 {
		t.Fatal("original TLS read was left")
	}
}

func TestTLSRejectsMismatchedIndex(t *testing.T) {
	dir, path := tlsFixture(t, "", mrsTpidrro|9)
	b, _ := os.ReadFile(path)
	maps, _ := plainMappings(b)
	index := tlsIndexPath(dir, maps[0])
	raw, _ := os.ReadFile(index)
	raw[8] ^= 1
	if err := os.WriteFile(index, raw, 0600); err != nil {
		t.Fatal(err)
	}
	if err := islandTLS(dir); err == nil {
		t.Fatal("accepted index for another cache")
	}
	after, _ := os.ReadFile(path)
	if !bytes.Equal(b, after) {
		t.Fatal("changed cache after rejecting index")
	}
}

func TestTLSLegacyLibraryScope(t *testing.T) {
	for _, name := range []string{"/usr/lib/libobjc.A.dylib", "/usr/lib/system/libsystem_pthread.dylib", "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", "/System/Library/Frameworks/Foundation.framework/Foundation"} {
		if !legacyTLSLibrary(name) {
			t.Fatal(name)
		}
	}
	for _, name := range []string{"", "/usr/lib/libother.dylib", "/System/Library/Frameworks/Other.framework/Other", "/usr/lib/system/sub/libother.dylib", "/usr/lib/system/libcorecrypto.dylib"} {
		if legacyTLSLibrary(name) {
			t.Fatal(name)
		}
	}
}

// Some iPhone caches have contiguous text mappings. The normal ARM64
// branch cannot reach a free page, even though these reads are indexed.
func TestTLSPackedCache(t *testing.T) {
	dir, path := tlsFixture(t, "", movFromX18|6, mrsTpidrro|9, mrsTpidrro|31)
	cache, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	// Move the fixture's mapping table clear of the UUID before
	// closing the gap between the executable and the next mapping.
	copy(cache[0x200:0x240], cache[0x40:0x80])
	le.PutUint32(cache[0x10:], 0x200)
	le.PutUint64(cache[0x220:], 0x11000)
	if err := os.WriteFile(path, cache, 0600); err != nil {
		t.Fatal(err)
	}
	if err := islandTLS(dir); err != nil {
		t.Fatal(err)
	}
	out, err := os.ReadFile(path + tlsIslandSuffix)
	if err != nil {
		t.Fatal(err)
	}
	if len(out) != islandAlign+8 || le.Uint32(out[0x14:]) != 0 ||
		!bytes.Equal(out[0x58:0x68], cache[0x58:0x68]) || string(out[0x1e0:0x1e4]) != "TSDR" ||
		le.Uint32(out[0x1e4:]) != 1 || le.Uint64(out[0x1e8:]) != islandAlign ||
		le.Uint64(out[islandAlign:]) != 0x10204<<5|9 {
		t.Fatal("expected one deferred TLS read and no mapped bridges")
	}
	got, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if le.Uint32(got[0x1200:]) != movFromX18|6 || le.Uint32(got[0x1204:]) != movFromX18|9 ||
		le.Uint32(got[0x1208:]) != insnNop {
		t.Fatal("unexpected persistent edit in a packed cache")
	}
}
