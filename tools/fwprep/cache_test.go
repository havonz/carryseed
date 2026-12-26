// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"testing"
)

// Encodings from the assembler (clang -arch arm64e).
var pauthCases = []struct {
	name     string
	in, want uint32
}{
	{"retab", 0xD65F0FFF, 0xD65F03C0},
	{"retaa", 0xD65F0BFF, 0xD65F03C0},
	{"braa x9, x13 -> br x9", 0xD71F092D, 0xD61F0120},
	{"blrab x1, x2 -> blr x1", 0xD73F0C22, 0xD63F0020},
	{"braaz x3 -> br x3", 0xD61F087F, 0xD61F0060},
	{"blrabz x4 -> blr x4", 0xD63F0C9F, 0xD63F0080},
	{"pacia x9, x13", 0xDAC101A9, insnNop},
	{"autdb x1, x2", 0xDAC11C41, insnNop},
	{"paciza x5", 0xDAC123E5, insnNop},
	{"autdzb x6", 0xDAC13FE6, insnNop},
	{"ldraa x0, [x1, #8] -> ldr", 0xF8201420, 0xF9400420},
	{"ldrab x2, [sp, #4088] -> ldr", 0xF8BFF7E2, 0xF947FFE2},
	{"ldraa x0, [x1, #-8] -> ldur", 0xF87FF420, 0xF85F8020},
	{"ldrab x0, [sp, #-256] -> ldur", 0xF8FE07E0, 0xF85003E0},
	{"ldraa x0, [x1, #-264]: no LDR takes it", 0xF87DF420, 0},
	{"ldraa x0, [x1, #-4096]: no LDR takes it", 0xF8600420, 0},
	{"ldraa x0, [x1, #8]! -> ldr pre-index", 0xF8201C20, 0xF8408C20},
	{"ldraa x0, [x1, #-256]! -> ldr pre-index", 0xF87E0C20, 0xF8500C20},
	{"ldraa x0, [x1, #248]! -> ldr pre-index", 0xF821FC20, 0xF84F8C20},
	{"ldraa x0, [x1, #256]!: no LDR takes it", 0xF8220C20, 0},
	{"xpacd x17", 0xDAC147F1, insnNop},
	{"xpaci x0: left (Options.NoPauth)", 0xDAC143E0, 0},
	{"pacga x0, x1, x2: left", 0x9AC23020, 0},
	{"fjcvtzs w0, d1: left", 0x1E7E0020, 0},
	{"pacibsp: a hint, left", 0xD503237F, 0},
	{"ret", 0xD65F03C0, 0},
}

func TestHostOptions(t *testing.T) {
	hw := func(bits ...uint64) func(uint64) bool {
		return func(bit uint64) bool {
			return slices.Contains(bits, bit)
		}
	}
	for _, c := range []struct {
		name    string
		goos    string
		goarch  string
		hwcap   func(uint64) bool
		ldar    bool
		noPauth bool
	}{
		{"Android without RCpc or PAuth", "android", "arm64", hw(), true, true},
		{"Android with both", "android", "arm64", hw(hwcapLRCPC, hwcapPACA), false, false},
		{"Android without RCpc", "android", "arm64", hw(hwcapPACA), true, false},
		{"Android without PAuth", "android", "arm64", hw(hwcapLRCPC), false, true},
		{"Linux without RCpc or PAuth", "linux", "arm64", hw(), true, true},
		{"a Mac: the defaults", "darwin", "arm64", hw(), false, false},
		{"not arm64", "android", "386", hw(), false, false},
	} {
		got := hostOptions(c.goos, c.goarch, c.hwcap)
		if got != (Options{Ldar: c.ldar, NoPauth: c.noPauth}) {
			t.Errorf("%s: got %+v, want Ldar %v NoPauth %v", c.name, got, c.ldar, c.noPauth)
		}
	}
}

// The cases of tests/host/plainformtest.cpp (kPauthLR, kCpa).
func TestPlainNewer(t *testing.T) {
	for _, c := range []struct {
		name     string
		in, want uint32
	}{
		{"pacibsppc", 0xDAC1A7FE, insnNop},
		{"paciasppc", 0xDAC1A3FE, insnNop},
		{"pacnbiasppc", 0xDAC183FE, insnNop},
		{"pacnbibsppc", 0xDAC187FE, insnNop},
		{"autiasppcr x16", 0xDAC1921E, insnNop},
		{"autibsppcr x16", 0xDAC1961E, insnNop},
		{"pacia171615", 0xDAC18BFE, insnNop},
		{"pacib171615", 0xDAC18FFE, insnNop},
		{"autia171615", 0xDAC1BBFE, insnNop},
		{"autib171615", 0xDAC1BFFE, insnNop},
		{"autiasppc label", 0xF380015F, insnNop},
		{"autibsppc label", 0xF3A0017F, insnNop},
		{"retaasppc label", 0x5500019F, insnRet},
		{"retabsppc label", 0x552001BF, insnRet},
		{"retaasppcr x16", 0xD65F0BF0, insnRet},
		{"retabsppcr x16", 0xD65F0FF0, insnRet},
		{"pacm: a hint, left", 0xD50324FF, 0},
		{"retab: plainPauth's", 0xD65F0FFF, 0},
		{"b.al: left", 0x5400001F, 0},
		{"addpt x25, x19, x8, lsl #5", 0x9A083679, 0x8B081679},
		{"addpt sp, sp, x8", 0x9A0823FF, 0x8B2863FF},
		{"subpt x2, x3, x4, lsl #3", 0xDA042C62, 0xCB040C62},
		{"subpt sp, sp, x8, lsl #4", 0xDA0833FF, 0xCB2873FF},
		{"addpt x1, sp, x8, lsl #7: no ADD takes it", 0x9A083FE1, 0},
		{"maddpt x0, x1, x2, x3", 0x9B620C20, 0x9B020C20},
		{"msubpt x0, x1, x2, x3", 0x9B628C20, 0x9B028C20},
		{"adc x0, x1, x2: left", 0x9A020020, 0},
		{"smaddl x0, w1, w2, x3: left", 0x9B220C20, 0},
	} {
		if got := plainNewer(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

func TestPlainPauth(t *testing.T) {
	for _, c := range pauthCases {
		if got := plainPauth(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

// One image in an executable mapping, named name (LC_ID_DYLIB): a retab and a pacia in its
// __text, data that looks like a pacia in its __const.
func pauthImage(name string) ([]byte, mapping) {
	const base, foff = 0x180000000, 0x4000
	b := make([]byte, foff+0x3000)
	put := func(off uint64, v uint32) { binary.LittleEndian.PutUint32(b[off:], v) }
	put64 := func(off uint64, v uint64) { binary.LittleEndian.PutUint64(b[off:], v) }
	const segSize, idSize = 72 + 2*80, 24 + 64
	h := uint64(foff)
	put(h, machMagic64)
	put(h+4, cpuTypeArm64)
	put(h+16, 2) // ncmds
	put(h+20, segSize+idSize)
	lc := h + 32
	put(lc, lcSegment64)
	put(lc+4, segSize)
	copy(b[lc+8:], "__TEXT")
	put(lc+64, 2) // nsects
	sect := func(s uint64, name string, addr, size uint64, flags uint32) {
		copy(b[s:], name)
		copy(b[s+16:], "__TEXT")
		put64(s+32, addr)
		put64(s+40, size)
		put(s+64, flags)
	}
	sect(lc+72, "__text", base+0x1000, 8, sectInstrPure|sectInstrSome)
	sect(lc+152, "__const", base+0x2000, 4, 0)
	id := lc + segSize
	put(id, lcIDDylib)
	put(id+4, idSize)
	put(id+8, 24) // the name's offset
	copy(b[id+24:], name)
	put(foff+0x1000, 0xD65F0FFF) // retab
	put(foff+0x1004, 0xDAC101A9) // pacia
	put(foff+0x2000, 0xDAC101A9) // data that looks like pacia
	return b, mapping{addr: base, size: 0x3000, foff: foff, initp: 5}
}

func words(b []byte, offs ...uint64) []uint32 {
	var out []uint32
	for _, o := range offs {
		out = append(out, binary.LittleEndian.Uint32(b[o:]))
	}
	return out
}

func TestRewritePauthSections(t *testing.T) {
	b, m := pauthImage("/usr/lib/libobjc.A.dylib")
	if n := rewriteCode(b, m, Options{}); n != 2 {
		t.Fatalf("rewrote %d, want 2", n)
	}
	got := words(b, m.foff+0x1000, m.foff+0x1004, m.foff+0x2000)
	if want := []uint32{insnRet, insnNop, 0xDAC101A9}; !slices.Equal(got, want) {
		t.Errorf("got %#08x, want %#08x", got, want)
	}
	if n := rewriteCode(b, m, Options{}); n != 0 {
		t.Errorf("second pass rewrote %d", n)
	}
}

// A mapping with no image holds the cache's stubs: only a stub's own branch changes.
func TestRewriteStubs(t *testing.T) {
	const foff = 0x4000
	b := make([]byte, foff+0x1000)
	for i, w := range []uint32{
		0xB02CF191, 0x9139A231, stubLoad, stubBranch, // adrp x17; add x17; ldr x16, [x17]; braa x16, x17
		stubBranch,             // the branch's bits alone: data
		0xDAC143F1, 0xD65F0FFF, // xpaci, retab: not a stub's
		stubLoad, 0xD61F0200, // rewritten already
	} {
		binary.LittleEndian.PutUint32(b[foff+0x800+i*4:], w)
	}
	m := mapping{addr: 0x188134000, size: 0x1000, foff: foff, initp: 5}
	want := append([]uint32{}, words(b, foff+0x800, foff+0x804, foff+0x808)...)
	want = append(want, 0xD61F0200, stubBranch, 0xDAC143F1, 0xD65F0FFF, stubLoad, 0xD61F0200)
	check := func(n, wantN int) {
		t.Helper()
		if n != wantN {
			t.Errorf("rewrote %d, want %d", n, wantN)
		}
		var got []uint32
		for i := uint64(0); i < 9; i++ {
			got = append(got, binary.LittleEndian.Uint32(b[foff+0x800+i*4:]))
		}
		if !slices.Equal(got, want) {
			t.Errorf("got %#08x, want %#08x", got, want)
		}
	}
	stubs := slices.Clone(want)
	want[3] = stubBranch
	check(rewriteCode(b, m, Options{}), 0) // a host with PAuth: as it is
	check(rewriteCode(b, m, Options{Ldar: true}), 0)
	want = stubs
	check(rewriteCode(b, m, Options{NoPauth: true}), 1)
	check(rewriteCode(b, m, Options{NoPauth: true}), 0)
}

// XPACI becomes a NOP only with Options.NoPauth; XPACLRI is a hint and stays.
func TestRewriteCodeXpaci(t *testing.T) {
	for _, o := range []Options{{}, {NoPauth: true}} {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint32(b[m.foff+0x1000:], 0xDAC143F1) // xpaci x17
		binary.LittleEndian.PutUint32(b[m.foff+0x1004:], 0xD50320FF) // xpaclri
		rewriteCode(b, m, o)
		want := []uint32{0xDAC143F1, 0xD50320FF}
		if o.NoPauth {
			want[0] = insnNop
		}
		if got := words(b, m.foff+0x1000, m.foff+0x1004); !slices.Equal(got, want) {
			t.Errorf("NoPauth %v: got %#08x, want %#08x", o.NoPauth, got, want)
		}
	}
}

// A mapping with an image is rewritten by its sections alone, stubs' bits in its data or not.
func TestRewriteStubsNotInImages(t *testing.T) {
	b, m := pauthImage("/usr/lib/libobjc.A.dylib")
	binary.LittleEndian.PutUint32(b[m.foff+0x2000:], stubLoad)
	binary.LittleEndian.PutUint32(b[m.foff+0x2004:], stubBranch)
	if n := rewriteCode(b, m, Options{NoPauth: true}); n != 2 {
		t.Fatalf("rewrote %d, want 2", n)
	}
	if got := words(b, m.foff+0x2000, m.foff+0x2004); !slices.Equal(got, []uint32{stubLoad, stubBranch}) {
		t.Errorf("data changed: %#08x", got)
	}
}

func TestPlainLdapr(t *testing.T) {
	for _, c := range []struct {
		name     string
		in, want uint32
	}{
		{"ldapr x0, [x1]", 0xF8BFC020, 0xC8DFFC20},
		{"ldapr w5, [x6]", 0xB8BFC0C5, 0x88DFFCC5},
		{"ldaprb w2, [x3]", 0x38BFC062, 0x08DFFC62},
		{"ldaprh w4, [sp]", 0x78BFC3E4, 0x48DFFFE4},
		{"ldapr xzr, [x7]", 0xF8BFC0FF, 0xC8DFFCFF},
		{"ldar x0, [x1]: left", 0xC8DFFC20, 0},
		{"retab: not this one's", 0xD65F0FFF, 0},
	} {
		if got := plainLdapr(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

// LDAPR becomes LDAR only with Options.Ldar.
func TestRewriteCodeLdar(t *testing.T) {
	for _, o := range []Options{{}, {Ldar: true}} {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint32(b[m.foff+0x1004:], 0xF8BFC020) // ldapr x0, [x1]
		rewriteCode(b, m, o)
		want := uint32(0xF8BFC020)
		if o.Ldar {
			want = 0xC8DFFC20
		}
		if got := words(b, m.foff+0x1004)[0]; got != want {
			t.Errorf("%+v: %#08x, want %#08x", o, got, want)
		}
	}
}

func TestRewritePauthKeepsCorecrypto(t *testing.T) {
	b, m := pauthImage("/usr/lib/system/libcorecrypto.dylib")
	if n := rewriteCode(b, m, Options{Ldar: true}); n != 0 {
		t.Errorf("rewrote %d in corecrypto, whose FIPS self-test hashes its code", n)
	}
}

// A cache file's header fields are the file's: a mapping table, a mapping or a
// rebase chain past its end is an error naming the file, not a slice-bounds panic
// (or a silently accepted mapping).
func TestMalformedCacheHeader(t *testing.T) {
	build := func(mutate func(b []byte)) []byte {
		b := make([]byte, 0x200)
		copy(b, "dyld_v1  arm64e")
		mutate(b)
		return b
	}
	for _, tc := range []struct {
		name   string
		mutate func(b []byte)
	}{
		{"slide mapping table", func(b []byte) {
			le.PutUint32(b[0x138:], 0x10000)
			le.PutUint32(b[0x13c:], 1)
		}},
		{"plain mapping table", func(b []byte) {
			le.PutUint32(b[0x10:], 0x10000)
			le.PutUint32(b[0x14:], 1)
		}},
		{"mapping out of the file", func(b []byte) {
			le.PutUint32(b[0x10:], 0x40)
			le.PutUint32(b[0x14:], 1)
			le.PutUint64(b[0x40+8:], 0x1000)  // size
			le.PutUint64(b[0x40+16:], 0x1000) // file offset
		}},
		{"slide info out of the file", func(b []byte) {
			le.PutUint32(b[0x138:], 0x40)
			le.PutUint32(b[0x13c:], 1)
			le.PutUint64(b[0x40+24:], 0x2000) // slide info offset
			le.PutUint64(b[0x40+32:], 0x100)  // slide info size
		}},
		{"rebase chain out of the file", func(b []byte) {
			le.PutUint32(b[0x138:], 0x80)
			le.PutUint32(b[0x13c:], 1)
			le.PutUint64(b[0x80+8:], 0x100)   // mapping size
			le.PutUint64(b[0x80+24:], 0x180)  // slide info offset
			le.PutUint64(b[0x80+32:], 0x40)   // slide info size
			le.PutUint32(b[0x180:], 5)        // version
			le.PutUint32(b[0x180+4:], 0x1000) // page size
			le.PutUint32(b[0x180+8:], 1)      // pages
			le.PutUint16(b[0x180+24:], 0x1F8) // a chain entry with 8 bytes...
			le.PutUint64(b[0x1F8:], 1<<52)    // ...whose next is 8 bytes past the file
		}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "dyld_shared_cache_arm64e")
			if err := os.WriteFile(path, build(tc.mutate), 0o644); err != nil {
				t.Fatal(err)
			}
			err := func() (err error) {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("prepareCacheFile panicked: %v", r)
					}
				}()
				return prepareCacheFile(path, Options{}, true)
			}()
			if err == nil {
				t.Fatal("malformed cache accepted")
			}
		})
	}
}

// patchCacheFile is a cache file with the two mappings the patches below live in, and
// the firmware's words at each patch's address; the second mapping is secondSize bytes.
func patchCacheFile(secondSize uint64) []byte {
	b := make([]byte, 0x2000+secondSize)
	copy(b, "dyld_v1  arm64e")
	tbl := uint64(0x40)
	le.PutUint32(b[0x10:], uint32(tbl))
	le.PutUint32(b[0x14:], 2)
	for i, m := range []mapping{
		{addr: 0x10000, size: 0x1000, foff: 0x1000},
		{addr: 0x20000, size: secondSize, foff: 0x2000},
	} {
		p := b[tbl+uint64(i)*32:]
		le.PutUint64(p, m.addr)
		le.PutUint64(p[8:], m.size)
		le.PutUint64(p[16:], m.foff)
	}
	le.PutUint32(b[0x1040:], 0x11111111)
	le.PutUint32(b[0x2040:], 0x22222222)
	if secondSize >= 0x48 {
		le.PutUint32(b[0x2044:], 0x33333333)
	}
	return b
}

func TestApplyCodePatches(t *testing.T) {
	old := activePatches
	activePatches = []codePatch{
		{addr: 0x10040, expect: []uint32{0x11111111}, words: []uint32{0xAAAAAAAA}},
		{addr: 0x20040, expect: []uint32{0x22222222, 0x33333333}, words: []uint32{0xBBBBBBBB, 0xCCCCCCCC}},
	}
	defer func() { activePatches = old }()
	reset := func(uuid string) {
		replaced.Lock()
		replaced.uuid, replaced.words = uuid, map[uint64]uint32{}
		replaced.Unlock()
	}

	reset("")
	b := patchCacheFile(0x48)
	if n, err := applyCodePatches(b); n != 2 || err != nil {
		t.Fatalf("made %d patches, %v, want 2", n, err)
	}
	if got, want := words(b, 0x1040, 0x2040, 0x2044), []uint32{0xAAAAAAAA, 0xBBBBBBBB, 0xCCCCCCCC}; !slices.Equal(got, want) {
		t.Errorf("got %#08x, want %#08x", got, want)
	}
	if n, err := applyCodePatches(b); n != 2 || err != nil {
		t.Errorf("a second run: %d, %v", n, err)
	}

	// A patch that does not fit in the file: the ones before it are not made either, and
	// no word of them is recorded to restore (the next run would find them made already).
	reset("5d2c3c24243038ad87c8de1e45cab89c")
	b = patchCacheFile(0x44)
	if _, err := applyCodePatches(b); err == nil {
		t.Fatal("a patch past the end of the file was made")
	}
	if got := le.Uint32(b[0x1040:]); got != 0x11111111 {
		t.Errorf("the first patch was made before the second failed: %#08x", got)
	}
	replaced.Lock()
	n := len(replaced.words)
	replaced.Unlock()
	if n != 0 {
		t.Errorf("%d words of a failed run would be restored", n)
	}

	// A patch whose expect is not there: nothing is made.
	reset("")
	b = patchCacheFile(0x48)
	le.PutUint32(b[0x2044:], 0x44444444)
	if _, err := applyCodePatches(b); err == nil {
		t.Fatal("a patch whose expect is not there was made")
	}
	if got := le.Uint32(b[0x1040:]); got != 0x11111111 {
		t.Errorf("the first patch was made before the second failed: %#08x", got)
	}

	// A patch that knows the replaced code by its digest alone: made where it is that code, left
	// where it is made already, and refused, with the ones before it, where it is other code.
	activePatches = []codePatch{
		{addr: 0x10040, expect: []uint32{0x11111111}, words: []uint32{0xAAAAAAAA}},
		{addr: 0x20040, sum: "044039e6fba2f8009382a5e2da0792ca603f8f397963d58975e179f836b480d2", words: []uint32{0xBBBBBBBB, 0xCCCCCCCC}},
	}
	reset("")
	b = patchCacheFile(0x48)
	for _, run := range []string{"first", "second"} {
		if n, err := applyCodePatches(b); n != 2 || err != nil {
			t.Fatalf("the %s run made %d patches, %v, want 2", run, n, err)
		}
		if got, want := words(b, 0x2040, 0x2044), []uint32{0xBBBBBBBB, 0xCCCCCCCC}; !slices.Equal(got, want) {
			t.Errorf("the %s run: got %#08x, want %#08x", run, got, want)
		}
	}
	b = patchCacheFile(0x48)
	le.PutUint32(b[0x2044:], 0x44444444)
	if _, err := applyCodePatches(b); err == nil {
		t.Fatal("a patch over other code than its digest's was made")
	}
	if got := words(b, 0x1040, 0x2040, 0x2044); !slices.Equal(got, []uint32{0x11111111, 0x22222222, 0x44444444}) {
		t.Errorf("a refused patch left %#08x", got)
	}
	activePatches[1] = codePatch{addr: 0x20040, expect: []uint32{0x22222222, 0x33333333}, words: []uint32{0xBBBBBBBB, 0xCCCCCCCC}}

	// What a cache with a list of its own replaced, for ikernel to put back for a GPU.
	reset("5d2c3c24243038ad87c8de1e45cab89c")
	b = patchCacheFile(0x48)
	if _, err := applyCodePatches(b); err != nil {
		t.Fatal(err)
	}
	replaced.Lock()
	got := replaced.words
	replaced.Unlock()
	want := map[uint64]uint32{0x10040: 0x11111111, 0x20040: 0x22222222, 0x20044: 0x33333333}
	if !maps.Equal(got, want) {
		t.Errorf("restore words %#x, want %#x", got, want)
	}
}

func TestMacCodePatchesAppliedAndNotRestored(t *testing.T) {
	old := activePatches
	defer func() {
		activePatches = old
		replaced.Lock()
		replaced.uuid, replaced.words = "", map[uint64]uint32{}
		replaced.Unlock()
	}()

	dir := t.TempDir()
	const macUUID = "c208f2eb29b03d9eba5645fd90e37b16"
	uuidBytes, err := hex.DecodeString(macUUID)
	if err != nil {
		t.Fatal(err)
	}
	b := make([]byte, 0x2000)
	copy(b, "dyld_v1  arm64e")
	copy(b[0x58:], uuidBytes)
	const tbl = 0x100
	le.PutUint32(b[0x10:], tbl)
	le.PutUint32(b[0x14:], 1)
	const mapAddr = 0x181E8C000
	const mapOff = 0x1000
	le.PutUint64(b[tbl:], mapAddr)
	le.PutUint64(b[tbl+8:], 0x1000)
	le.PutUint64(b[tbl+16:], mapOff)
	patchOff := uint64(mapOff + (macCodePatches[0].addr - mapAddr))
	le.PutUint32(b[patchOff:], macCodePatches[0].expect[0])

	cachePath := filepath.Join(dir, "dyld_shared_cache_arm64e")
	if err := os.WriteFile(cachePath, b, 0o555); err != nil {
		t.Fatal(err)
	}

	// Patch a sealed (0555) cache twice: word is patched, mode stays 0555, no restore files.
	for i := 0; i < 2; i++ {
		if err := patchCache(dir); err != nil {
			t.Fatalf("pass %d: patchCache: %v", i+1, err)
		}
	}
	gotBytes, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	if got := le.Uint32(gotBytes[patchOff:]); got != macCodePatches[0].words[0] {
		t.Fatalf("patched word = %#08x, want %#08x", got, macCodePatches[0].words[0])
	}
	st, err := os.Stat(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	if st.Mode().Perm() != 0o555 {
		t.Fatalf("sealed mode = %#o, want 0555", st.Mode().Perm())
	}
	for _, rf := range []string{restoreFile, appsRestoreFile} {
		if _, err := os.Stat(filepath.Join(dir, rf)); err == nil {
			t.Fatalf("macOS cache unexpectedly wrote %s", rf)
		}
	}

	// Defense in depth: even if a stray idroid-restore exists with macUUID, saveAppsRestore
	// must neither panic nor write idroid-restore-apps.
	if err := os.WriteFile(filepath.Join(dir, restoreFile), []byte("uuid "+macUUID+"\n181e8c00c 39556108\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := saveAppsRestore(dir); err != nil {
		t.Fatalf("saveAppsRestore: %v", err)
	}
	if _, err := os.Stat(filepath.Join(dir, appsRestoreFile)); err == nil {
		t.Fatal("saveAppsRestore wrote apps restore file for non-GPU-restorable macOS cache")
	}
}

func TestAdrpMatchesHandEncoded(t *testing.T) {
	// The hand-encoded renderer tests above: adrp x9 at 0x1BBD22E30 and 0x222D74AF8.
	for _, c := range []struct {
		at   uint64
		want uint32
	}{{0x1BBD22E30, 0xF0E42EE9}, {0x222D74AF8, 0xB0B0AC69}, {0x2051E8F9C, 0xB0BF88C9}} {
		if got := adrp(c.at, 9, rendererWord); got != c.want {
			t.Errorf("adrp at %#x = %#x, want %#x", c.at, got, c.want)
		}
	}
}

func TestWeatherSkyPatchesFitPadding(t *testing.T) {
	for _, p := range weatherSkyPatches() {
		if p.addr >= 0x2053FAA88 && p.addr+4*uint64(len(p.words)) > 0x2053FB000 {
			t.Errorf("patch at %#x runs past WeatherUI's padding", p.addr)
		}
	}
}

// The setter's own first word is adrp x8 to lockClockPage, as the patch's expect says, and
// its trampoline fits the padding after CoverSheetKit's __TEXT.
func TestLockClockPatch(t *testing.T) {
	if got := adrp(lockClockSetter, 8, lockClockPage); got != 0xF01C2108 {
		t.Errorf("adrp x8 at the setter = %#x, want 0xf01c2108", got)
	}
	p := lockClockPatches()
	if end := p[1].addr + 4*uint64(len(p[1].words)); p[1].addr < 0x1B4180C58 || end > 0x1B4181000 {
		t.Errorf("trampoline %#x-%#x leaves the padding", p[1].addr, end)
	}
}

func TestX1Cache(t *testing.T) {
	old := activePatches
	defer func() { activePatches = old }()
	const main = "dyld_shared_cache_arm64e_x1"
	const sub = main + ".78.dyldreadonly"
	src, dir := t.TempDir(), t.TempDir()
	b := patchCacheFile(0x1000)
	copy(b, "dyld_v1 arm64ex1")
	for _, name := range []string{main, sub, main + ".01", main + ".symbols", main + ".atlas", main + ".a2s", arm64eCache + ".02"} {
		if err := os.WriteFile(filepath.Join(src, name), b, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	if err := cloneCache(src, dir); err != nil {
		t.Fatal(err)
	}
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, entry := range entries {
		names = append(names, entry.Name())
	}
	if !slices.Equal(names, []string{main, main + ".01", sub}) {
		t.Fatalf("cloned %v", names)
	}
	if err := prepareCache(dir, Options{}, nil); err != nil {
		t.Fatal(err)
	}
	if len(activePatches) != 0 {
		t.Fatal("unknown x1 UUID inherited phone patches")
	}
	if err := os.WriteFile(filepath.Join(dir, arm64eCache), b, 0o600); err != nil {
		t.Fatal(err)
	}
	files, err := cacheFiles(dir)
	if err != nil || !slices.Equal(files, []string{filepath.Join(dir, arm64eCache)}) {
		t.Fatalf("mixed cache families: %v, %v", files, err)
	}
	selectCodePatches(files[0])
	if len(activePatches) != 0 {
		t.Fatal("unknown arm64e UUID inherited phone patches")
	}
}

func TestIOSCachePatches(t *testing.T) {
	old := activePatches
	defer func() { activePatches = old }()
	root := os.Getenv("FWPREP_TEST_FW")
	if root == "" {
		root = "../../work/fw"
	}
	for _, tc := range []struct {
		name, path, uuid string
		patches          []codePatch
	}{
		{"phone26", "23G90-iPhone14,7/23G90__iPhone14,7", phone26CacheUUID, phone26CodePatches},
		{"phone", "24B156-iPhone14,7/24B156__iPhone14,7", phoneCacheUUID, codePatches},
		{"pad", "ipad/24B156__iPad14,1_2", padCacheUUID, padCodePatches},
		{"air", "ipadair/cache/24B156__iPad16,8_9_10_11", airCacheUUID, airCodePatches},
	} {
		t.Run(tc.name, func(t *testing.T) {
			dir := filepath.Join(root, tc.path)
			main := filepath.Join(dir, arm64eCache)
			if _, err := os.Stat(main); os.IsNotExist(err) {
				t.Skip("no local firmware cache")
			}
			files, err := cacheFiles(dir)
			if err != nil {
				t.Fatal(err)
			}
			selectCodePatches(main)
			if len(activePatches) != len(tc.patches) || len(activePatches) == 0 || &activePatches[0] != &tc.patches[0] {
				t.Fatalf("expected patch list for %s", tc.uuid)
			}
			seen := make(map[uint64]bool)
			already := 0
			for _, path := range files {
				if !cacheFileName.MatchString(filepath.Base(path)) {
					continue
				}
				// Exercise the production checks without changing the extracted firmware.
				f, err := os.Open(path)
				if err != nil {
					t.Fatal(err)
				}
				info, err := f.Stat()
				if err != nil {
					f.Close()
					t.Fatal(err)
				}
				b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_PRIVATE)
				f.Close()
				if err != nil {
					t.Fatal(err)
				}
				maps, err := plainMappings(b)
				if err != nil {
					t.Fatalf("%s: %v", path, err)
				}
				for _, m := range maps {
					for _, p := range activePatches {
						if p.addr < m.addr || p.addr >= m.addr+m.size {
							continue
						}
						if p.sum == "" && len(p.expect) == 0 {
							t.Fatalf("unchecked patch at %#x", p.addr)
						}
						if seen[p.addr] {
							t.Fatalf("duplicate patch at %#x", p.addr)
						}
						seen[p.addr] = true
						off := m.foff + p.addr - m.addr
						same := true
						for i, w := range p.words {
							same = same && le.Uint32(b[off+uint64(i)*4:]) == w
						}
						if same {
							already++
							t.Logf("%#x already patched", p.addr)
						}
					}
				}
				_, err = applyCodePatches(b)
				syscall.Munmap(b)
				if err != nil {
					t.Fatalf("%s: %v", path, err)
				}
			}
			for _, p := range activePatches {
				if !seen[p.addr] {
					t.Errorf("unmapped patch at %#x", p.addr)
				}
			}
			t.Logf("%d original, %d already patched", len(seen)-already, already)
		})
	}
}

// Original code hashes cannot catch a replacement that loads the other
// device's data. Check the encoded references even without local firmware.
func TestIOSPatchTargets(t *testing.T) {
	for _, tc := range []struct {
		uuid                                                         string
		posterPage, posterOffset, overlayPage, modulePage, colorLoad uint32
	}{
		{phoneCacheUUID, 0x902434B4, 0x9136C294, 0xD0204448, 0xD020DD28, 0xF9476D00},
		{padCacheUUID, 0x902432D4, 0x91264294, 0xB02043C8, 0xB020DCA8, 0xF9460D00},
		{airCacheUUID, 0x90243214, 0x91184294, 0xB0204408, 0xB020DCE8, 0xF943C900},
	} {
		dir := t.TempDir()
		main := filepath.Join(dir, arm64eCache)
		header := make([]byte, 0x68)
		if _, err := hex.Decode(header[0x58:], []byte(tc.uuid)); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(main, header, 0600); err != nil {
			t.Fatal(err)
		}
		old := activePatches
		selectCodePatches(main)
		words := map[uint64]uint32{}
		for _, p := range activePatches {
			for i, w := range p.words {
				words[p.addr+4*uint64(i)] = w
			}
		}
		activePatches = old
		for addr, want := range map[uint64]uint32{
			0x222D74B04: tc.posterPage, 0x222D74B0C: tc.posterOffset,
			0x227977594: tc.overlayPage, 0x227977598: tc.colorLoad,
			0x22665B7C4: tc.modulePage, 0x22665B7C8: tc.colorLoad,
		} {
			if got := words[addr]; got != want {
				t.Errorf("%s at %#x: got %#x, want %#x", tc.uuid, addr, got, want)
			}
		}
	}
}

// A cache prepared before plainNewer gets it once, when patchCache next goes through it; an
// iPhone 14's generation, which has no such instructions, is not looked through.
func TestRefreshPlainNewer(t *testing.T) {
	old := activePatches
	defer func() { activePatches = old }()
	const text = 0x4000 + 0x1000
	for _, c := range []struct {
		name string
		want []uint32
	}{
		{arm64eCache + "_x1", []uint32{insnNop, insnRet, 0x8B081679, 0xDAC1A7FE}},
		{arm64eCache, []uint32{0xDAC1A7FE, 0x552001BF, 0x9A083679, 0xDAC1A7FE}},
	} {
		dir := t.TempDir()
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		copy(b, "dyld_v1  arm64e")
		put := func(off uint64, v uint32) { binary.LittleEndian.PutUint32(b[off:], v) }
		put(0x10, 0x200) // the mappings: one, executable
		put(0x14, 1)
		binary.LittleEndian.PutUint64(b[0x200:], m.addr)
		binary.LittleEndian.PutUint64(b[0x208:], m.size)
		binary.LittleEndian.PutUint64(b[0x210:], m.foff)
		put(0x218, 5)
		put(0x21C, 5)
		binary.LittleEndian.PutUint64(b[m.foff+32+72+40:], 12) // __text: three instructions
		put(text, 0xDAC1A7FE)                                  // pacibsppc
		put(text+4, 0x552001BF)                                // retabsppc
		put(text+8, 0x9A083679)                                // addpt x25, x19, x8, lsl #5
		put(0x4000+0x2000, 0xDAC1A7FE)                         // data that looks like pacibsppc
		path := filepath.Join(dir, c.name)
		if err := os.WriteFile(path, b, 0o600); err != nil {
			t.Fatal(err)
		}
		read := func() []uint32 {
			got, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			return words(got, text, text+4, text+8, 0x4000+0x2000)
		}
		if err := patchCache(dir); err != nil {
			t.Fatal(err)
		}
		if got := read(); !slices.Equal(got, c.want) {
			t.Errorf("%s: got %#08x, want %#08x", c.name, got, c.want)
		}
		_, err := os.Stat(filepath.Join(dir, plainNewerFile))
		if x1 := strings.HasSuffix(c.name, "_x1"); (err == nil) != x1 {
			t.Errorf("%s: the file that says it is done: %v", c.name, err)
		}
		// Once: what is there the next time is left.
		if err := os.WriteFile(path, b, 0o600); err != nil {
			t.Fatal(err)
		}
		if err := patchCache(dir); err != nil {
			t.Fatal(err)
		}
		if got := read(); !slices.Equal(got, []uint32{0xDAC1A7FE, 0x552001BF, 0x9A083679, 0xDAC1A7FE}) {
			t.Errorf("%s: gone through twice: %#08x", c.name, got)
		}
	}
}

func TestX1CSSC(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, arm64eCache+"_x1")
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
	le.PutUint64(section[40:], 4)
	le.PutUint32(section[64:], sectInstrPure)
	le.PutUint32(h[0x200:], 0xdac01820) // CTZ X0, X1
	if err := os.WriteFile(path, b, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := islandCSSC(dir, true); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(dir, islandFile)); !os.IsNotExist(err) {
		t.Fatalf("unexpected islands on a host with CSSC: %v", err)
	}
	if native, err := os.ReadFile(path); err != nil || !bytes.Equal(native, b) {
		t.Fatalf("native CSSC cache changed: %v", err)
	}
	for range 2 {
		if err := islandCSSC(dir, false); err != nil {
			t.Fatal(err)
		}
	}
	cache, err := os.ReadFile(path)
	if err != nil || le.Uint32(cache[0x1200:]) != branch(0x10200, 0x14000) {
		t.Fatalf("missing branch to island: %v", err)
	}
	code, err := os.ReadFile(filepath.Join(dir, islandFile))
	if err != nil || len(code) < islandAlign+12 || le.Uint32(code[islandAlign:]) != 0xdac00020 ||
		le.Uint32(code[islandAlign+4:]) != 0xdac01000 || le.Uint32(code[islandAlign+8:]) != branch(0x14008, 0x10204) {
		t.Fatalf("expected RBIT, CLZ and branch back: %v", err)
	}
}

// Synthetic entries in both encodings must resolve to the same mapped addresses.
func TestCacheSlideLayouts(t *testing.T) {
	const base = 0x180000000
	for _, v := range []uint32{3, 5} {
		b := make([]byte, 0x1020)
		m := mapping{size: 4096, sfoff: 4096, sfsize: 32}
		header := b[m.sfoff:]
		le.PutUint32(header, v)
		le.PutUint32(header[4:], 4096)
		le.PutUint32(header[8:], 1)
		le.PutUint64(header[16:], base)
		le.PutUint16(header[24:], 16)
		if v == 3 {
			le.PutUint64(b[16:], 2<<51|0xab<<43|(base+1234))
		} else {
			le.PutUint64(b[16:], 2<<52|0xab<<34|1234)
		}
		le.PutUint64(b[32:], 1<<63|333)
		if n, err := applyCacheSlide(b, m); err != nil || n != 2 || le.Uint64(b[16:]) != 0xab000001800004d2 || le.Uint64(b[32:]) != base+333 {
			t.Errorf("slide v%d: n=%d err=%v", v, n, err)
		}
	}
}
