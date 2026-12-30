// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from tiiime, tiann/iDroid PR #2456 (9aa4239b), GPL-3.0-or-later.

package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// An arm64e_x1 cache (an iPhone Duo's) is built for Armv9.5, and has some 690,000 of CSSC's
// scalar CTZ, ABS and minimum and maximum (UMAX, SMIN...) in its code: operator new's first
// instruction is a UMAX. A host without CSSC traps on each, and ikernel does it in software
// (kernel/isa_compat.cpp), some microseconds every time: far too slow for code that runs that
// often. None has a plain form of one instruction. So each becomes a branch to a few plain
// instructions that do the same and branch back: an island, in the cache's unused address
// space (the gaps between its mappings), which a branch reaches from anywhere in its 128 MB.
// The islands are a file of their own beside the cache, with a header and mappings as a
// subcache's: ikernel maps it with the others, and the guest's dyld, which reads its subcaches
// from the main file, never knows it.
//
// A minimum or maximum, and ABS, compare: their islands set the flags. Where the code that follows
// sets them again, or calls or returns, before anything may read them (flagsDead), that is all;
// elsewhere the island keeps them in a register saved on the stack meanwhile. CTZ is RBIT and CLZ,
// CNT counts in a vector register it saves likewise.
const islandFile = "dyld_shared_cache_arm64e_x1.idroid-islands"

const (
	islandAlign   = 0x4000     // the cache's page
	islandReach   = 127 << 20  // a branch's reach, with a margin
	islandMaxSize = 12 * 4     // the longest island
	cmpShifted    = 0x6B00001F // SUBS ZR, Rn, Rm (CMP), | sf
	cselBase      = 0x1A800000 // CSEL Rd, Rn, Rm, cond, | sf
	csnegBase     = 0x5A800400 // CSNEG Rd, Rn, Rm, cond, | sf
	subsImm       = 0x7100001F // SUBS ZR, Rn, #imm12 (CMP), | sf
	addsImm       = 0x3100001F // ADDS ZR, Rn, #imm12 (CMN), | sf
	movzBase      = 0x52800000 // MOVZ Rd, #imm16, | sf
	movnBase      = 0x12800000 // MOVN Rd, #imm16, | sf
	rbitBase      = 0x5AC00000 // RBIT Rd, Rn, | sf
	clzBase       = 0x5AC01000 // CLZ Rd, Rn, | sf
	condGT        = 0xC
	condHI        = 0x8
	condLT        = 0xB
	condLO        = 0x3
	condGE        = 0xA
	condHS        = 0x2
	condLE        = 0xD
	condLS        = 0x9
	condPL        = 0x5
)

// csscKind is what CSSC instruction w is: "ctz", "cnt", "abs", "minmax" (registers), "minmaxi"
// (immediate), or "".
func csscKind(w uint32) string {
	switch {
	case w&0x7FFFFC00 == 0x5AC01800:
		return "ctz"
	case w&0x7FFFFC00 == 0x5AC01C00:
		return "cnt"
	case w&0x7FFFFC00 == 0x5AC02000:
		return "abs"
	case w&0x7FE0F000 == 0x1AC06000:
		return "minmax"
	case w&0x7FF00000 == 0x11C00000:
		return "minmaxi"
	}
	return ""
}

// flagRole says what w does with NZCV: 'r' reads them (or may), 'w' sets them without reading,
// 'c' is a call or a return (after which no code reads them: AAPCS64 keeps none across), 'b' an
// unconditional branch to a label, 'z' a compare-and-branch or test-and-branch (two ways on),
// 'u' an indirect branch or what is not looked into (SVE, SME, system instructions), 0 none.
func flagRole(w uint32) byte {
	switch {
	case w&0xFFFFF01F == 0xD503201F, w&0xFFFFF01F == 0xD503301F, w&0xFFF00000 == 0xD5300000 && w&0xFFFFFFE0 != 0xD53B4200:
		return 0 // hints (NOP, PACIBSP...), barriers, MRS of anything but NZCV
	case w&0xFF000010 == 0x54000000, w&0xFF000010 == 0x54000010: // B.cond, BC.cond
		return 'r'
	case w&0x1FE00000 == 0x1A800000: // CSEL, CSINC, CSINV, CSNEG
		return 'r'
	case w&0x3FE00000 == 0x3A400000: // CCMN, CCMP
		return 'r'
	case w&0x1FE0FC00 == 0x1A000000: // ADC, ADCS, SBC, SBCS
		return 'r'
	case w&0x5F200C00 == 0x1E200C00, w&0x5F200C00 == 0x1E200400: // FCSEL, FCCMP{E}
		return 'r'
	case w&0xFFFFFFE0 == 0xD53B4200: // MRS Xt, NZCV
		return 'r'
	case w&0xFFE07C10 == 0xBA000400, w&0xBFFFBC1F == 0x3A00080D: // RMIF, SETF8/16
		return 'r'
	case w&0xFFFFF0FF == 0xD500401F: // CFINV, XAFLAG, AXFLAG
		return 'r'
	case w&0xFFFFFFE0 == 0xD51B4200: // MSR NZCV, Xt
		return 'w'
	case w&0x1F800000 == 0x11000000 && w&(1<<29) != 0: // ADDS, SUBS (immediate)
		return 'w'
	case w&0x1F000000 == 0x0B000000 && w&(1<<29) != 0: // ADDS, SUBS (shifted, extended register)
		return 'w'
	case w&0x7F800000 == 0x72000000, w&0x7F000000 == 0x6A000000: // ANDS (immediate), ANDS, BICS
		return 'w'
	case w&0xFF20FC07 == 0x1E202000: // FCMP, FCMPE
		return 'w'
	case w&0xFC000000 == 0x94000000: // BL
		return 'c'
	case w&0xFFFFFC1F == 0xD63F0000, w&0xFEFFF800 == 0xD63F0800: // BLR, BLRAA, BLRAB{Z}
		return 'c'
	case w&0xFFFFFC1F == 0xD65F0000, w == 0xD65F0BFF, w == 0xD65F0FFF: // RET, RETAA, RETAB
		return 'c'
	case w&0xFC000000 == 0x14000000:
		return 'b'
	case w&0x7E000000 == 0x34000000, w&0x7E000000 == 0x36000000: // CB{N}Z, TB{N}Z
		return 'z'
	case w&0xFE000000 == 0xD6000000: // BR, BRAA and the rest of the branches by register
		return 'u'
	case w&0x1E000000 == 0x04000000 || w&0x9E000000 == 0x80000000: // SVE, SME
		return 'u'
	case w&0xFFC00000 == 0xD5000000 || w&0xFF800000 == 0xD5000000: // system (MSR, SYS...)
		return 'u'
	}
	return 0
}

// flagsDead says whether, on every way on from off (a word's offset in b, in [start, end)),
// NZCV are set again, or a call or return comes, before anything may read them.
func flagsDead(b []byte, off, start, end uint64, budget *int) bool {
	for {
		if *budget <= 0 || off < start || off+4 > end {
			return false
		}
		*budget--
		w := le.Uint32(b[off:])
		switch flagRole(w) {
		case 'r', 'u':
			return false
		case 'w', 'c':
			return true
		case 'b':
			off = uint64(int64(off) + int64(int32(w<<6)>>4)) // imm26
			continue
		case 'z':
			var to uint64
			if w&0x7E000000 == 0x34000000 {
				to = uint64(int64(off) + int64(int32(w<<8)>>11)) // imm19
			} else {
				to = uint64(int64(off) + int64(int32(w<<13)>>16)) // imm14
			}
			if !flagsDead(b, to, start, end, budget) {
				return false
			}
		}
		off += 4
	}
}

// islandCode is the plain code for CSSC instruction w at pc, its island at at, which ends in a
// branch back to pc+4. dead says whether the flags are free after it: where they are not, the
// island keeps them in a register it saves below the stack's red zone (Darwin's 128 bytes), as
// CNT keeps the vector register it counts in. A result into ZR is no island: nop says so (the
// word becomes a NOP). nil for what is no CSSC instruction.
func islandCode(w uint32, pc, at uint64, dead bool) (code []uint32, nop bool) {
	sf := w & (1 << 31)
	rd, rn, rm := w&0x1F, (w>>5)&0x1F, (w>>16)&0x1F
	kind := csscKind(w)
	if kind == "" {
		return nil, false
	}
	if rd == 31 {
		return nil, true
	}
	var body []uint32 // ends where the island goes back; a branch to len(body) is one there
	flags := false    // the body sets the flags
	switch kind {
	case "ctz":
		body = []uint32{sf | rbitBase | rn<<5 | rd, sf | clzBase | rd<<5 | rd}
	case "cnt":
		fmovIn := uint32(0x1E27001F) // FMOV S31, Wn
		if sf != 0 {
			fmovIn = 0x9E67001F // FMOV D31, Xn
		}
		body = []uint32{islandSubSP, 0x3D8003FF, fmovIn | rn<<5, 0x0E205BFF, 0x0E31BBFF, 0x1E2603E0 | rd,
			0x3DC003FF, islandAddSP} // STR Q31; CNT V31.8B; ADDV B31; FMOV Wd, S31; LDR Q31
	case "abs":
		flags = true
		body = []uint32{sf | subsImm | rn<<5, sf | csnegBase | rn<<16 | condPL<<12 | rn<<5 | rd}
	case "minmax":
		flags = true
		cond := []uint32{condGT, condHI, condLT, condLO}[(w>>10)&3]
		body = []uint32{sf | cmpShifted | rm<<16 | rn<<5, sf | cselBase | rm<<16 | cond<<12 | rn<<5 | rd}
	case "minmaxi":
		flags = true
		opc := (w >> 18) & 3
		imm8 := (w >> 10) & 0xFF
		v := int64(imm8)
		if opc&1 == 0 { // SMAX, SMIN: signed
			v = int64(int8(imm8))
		}
		mov := sf | movzBase | uint32(v)<<5 | rd
		if v < 0 {
			mov = sf | movnBase | uint32(^v)&0xFFFF<<5 | rd
		}
		if rd != rn {
			cond := []uint32{condGT, condHI, condLT, condLO}[opc]
			body = []uint32{mov, sf | cmpShifted | rd<<16 | rn<<5, sf | cselBase | rd<<16 | cond<<12 | rn<<5 | rd}
			break
		}
		// Rd is Rn: it stays where it is the answer already (a W one written again, for its
		// upper half), else it is the immediate.
		cmp := sf | subsImm | uint32(v)<<10 | rn<<5
		if v < 0 {
			cmp = sf | addsImm | uint32(-v)<<10 | rn<<5
		}
		keep := []uint32{condGE, condHS, condLE, condLS}[opc]
		if sf == 0 {
			body = []uint32{cmp, 0x54000060 | keep, mov, 0x14000002, 0x2A0003E0 | rn<<16 | rd} // B.keep +12; B +8
		} else {
			body = []uint32{cmp, 0x54000040 | keep, mov} // B.keep +8
		}
	}
	if flags && !dead {
		// Any register but the instruction's own holds the flags meanwhile.
		t := uint32(9)
		for t == rd || t == rn || t == rm {
			t++
		}
		code = []uint32{islandSubSP, 0xF90003E0 | t, 0xD53B4200 | t} // STR Xt, [SP]; MRS Xt, NZCV
		code = append(code, body...)
		code = append(code, 0xD51B4200|t, 0xF94003E0|t, islandAddSP) // MSR NZCV, Xt; LDR Xt, [SP]
	} else {
		code = append(code, body...)
	}
	back := at + uint64(len(code))*4
	return append(code, branch(back, pc+4)), false
}

const (
	islandSubSP = 0xD10243FF // SUB SP, SP, #144: below the red zone, 16 bytes of the island's
	islandAddSP = 0x910243FF // ADD SP, SP, #144
)

type islandGap struct{ lo, hi, next uint64 }

// islandCSSC puts CSSC's islands in the cache in dir, an arm64e_x1 one, where its file of
// islands is not there yet (cloneCache removes it with the files it replaces). Only instruction sections are looked at, and not corecrypto's.
func islandCSSC(dir string, hasCSSC bool) error {
	if hasCSSC {
		return nil
	}
	return cacheIslands(dir, false)
}

func islandTLS(dir string) error { return cacheIslands(dir, true) }

type islandEdit struct {
	Off  uint64
	Word uint32
}

func resumeTLS(dir, journal string) error {
	raw, err := os.ReadFile(journal)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return err
	}
	var edits map[string][]islandEdit
	if err := json.Unmarshal(raw, &edits); err != nil {
		return err
	}
	for name, changes := range edits {
		if filepath.Base(name) != name {
			return fmt.Errorf("invalid TLS journal path")
		}
		if err := mapFile(filepath.Join(dir, name), func(b []byte) error {
			for _, c := range changes {
				if len(b) < 4 || c.Off > uint64(len(b)-4) {
					return fmt.Errorf("TLS journal offset outside cache")
				}
				w := le.Uint32(b[c.Off:])
				if w != c.Word && w&mrsTpidrroMask != movFromX18 {
					return fmt.Errorf("TLS journal instruction changed")
				}
			}
			for _, c := range changes {
				le.PutUint32(b[c.Off:], c.Word)
			}
			return nil
		}); err != nil {
			return err
		}
	}
	return os.Remove(journal)
}

func cacheIslands(dir string, tls bool) error {
	main, err := cacheMain(dir)
	if err != nil {
		return err
	}
	if !tls && !strings.HasSuffix(main, "_x1") {
		return nil
	}
	name, label := islandFile, "CSSC"
	if tls {
		name, label = filepath.Base(main)+tlsIslandSuffix, "TLS"
	}
	if _, err := os.Stat(filepath.Join(dir, name)); !os.IsNotExist(err) {
		if err == nil && tls {
			return resumeTLS(dir, filepath.Join(dir, name+".pending"))
		}
		return err
	}
	all, err := filepath.Glob(main + "*")
	if err != nil {
		return err
	}
	var files []string
	var maps []mapping
	var base, regionEnd, dynLo, dynHi uint64
	var mainUUID [16]byte
	for _, p := range all {
		source := sourceCacheFile(filepath.Base(p))
		if !source && filepath.Base(p) != islandFile &&
			filepath.Base(p) != filepath.Base(main)+tlsIslandSuffix {
			continue
		}
		// Mapped, not read: only the header and its mapping table are looked at here, and a
		// subcache is some gigabytes.
		err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			m, err := plainMappings(b)
			if err != nil {
				return err
			}
			if p == main {
				copy(mainUUID[:], b[0x58:0x68])
				base = m[0].addr
				regionEnd = base + le.Uint64(b[0xE8:])
				dynLo, dynHi = base+le.Uint64(b[0x1F0:]), base+le.Uint64(b[0x1F0:])+le.Uint64(b[0x1F8:])
			}
			maps = append(maps, m...)
			if source {
				files = append(files, p)
			}
			return nil
		})
		if err != nil {
			return err
		}
	}
	sort.Slice(maps, func(i, j int) bool { return maps[i].addr < maps[j].addr })
	var gaps []*islandGap
	for i := 0; i+1 < len(maps); i++ {
		lo := (maps[i].addr + maps[i].size + islandAlign - 1) &^ (islandAlign - 1)
		hi := maps[i+1].addr &^ (islandAlign - 1)
		if hi > regionEnd {
			hi = regionEnd
		}
		if lo < dynHi && dynLo < hi { // the dynamic region ikernel makes: the larger side of it
			if dynLo <= lo && dynHi >= hi {
				continue
			}
			if dynLo > lo && (dynHi >= hi || dynLo-lo > hi-dynHi) {
				hi = dynLo &^ (islandAlign - 1)
			} else {
				lo = (dynHi + islandAlign - 1) &^ (islandAlign - 1)
			}
		}
		if hi > lo+islandAlign || (tls && hi == lo+islandAlign) {
			gaps = append(gaps, &islandGap{lo, hi, lo})
		}
	}
	space := uint64(islandMaxSize)
	if tls {
		space = 3 * 4
	}
	place := func(pc uint64) *islandGap {
		var best *islandGap
		var bestDist uint64
		for _, g := range gaps {
			if g.next+space > g.hi {
				continue
			}
			d := g.next - pc
			if pc > g.next {
				d = pc - g.next
			}
			if d < islandReach && (best == nil || d < bestDist) {
				best, bestDist = g, d
			}
		}
		return best
	}
	words := map[*islandGap][]uint32{}
	// Publish executable targets before any branch. Interrupted installs can
	// still emulate the instructions that were not yet replaced.
	type edit = islandEdit
	edits := make(map[string][]edit)
	var deferred []uint64
	made, left, nops := 0, 0, 0
	for _, p := range files {
		err := mapFile(p, func(b []byte) error {
			plain, err := plainMappings(b)
			if err != nil {
				return err
			}
			for _, m := range plain {
				if m.initp&4 == 0 {
					continue
				}
				sites, indexed, err := readTLSIndex(dir, b, m)
				if tls && err != nil {
					return err
				}
				eachNamedCodeSection(b, m, func(name string, from, size uint64) {
					for off := from; off+4 <= from+size; off += 4 {
						w := le.Uint32(b[off:])
						if tls {
							if indexed {
								if expected, ok := sites[off]; !ok || w != expected {
									continue
								}
							} else if !legacyTLSLibrary(name) || w&31 == 18 || w&31 == 31 {
								continue
							}
						}
						if (tls && w&mrsTpidrroMask != movFromX18) ||
							(!tls && csscKind(w) == "") {
							continue
						}
						pc := m.addr + off - m.foff
						if tls && w&31 == 31 {
							edits[p] = append(edits[p], edit{off, insnNop})
							nops++
							continue
						}
						g := place(pc)
						if g == nil {
							if tls {
								// Packed caches can have no free page within branch
								// range. Leave their original words usable on rollback.
								deferred = append(deferred, pc<<5|uint64(w&31))
							}
							left++
							continue
						}
						var code []uint32
						var nop bool
						if tls {
							code = tlsIslandCode(w, pc, g.next)
						} else {
							budget := 64
							dead := flagsDead(b, off+4, from, from+size, &budget)
							code, nop = islandCode(w, pc, g.next, dead)
						}
						if nop {
							edits[p] = append(edits[p], edit{off, insnNop})
							nops++
							continue
						}
						if code == nil {
							left++
							continue
						}
						words[g] = append(words[g], code...)
						edits[p] = append(edits[p], edit{off, branch(pc, g.next)})
						g.next += uint64(len(code)) * 4
						made++
					}
				})
			}
			return nil
		})
		if err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	// The file: a header of 0x4000 bytes (magic, mapping table at 0x200), then each used gap's
	// islands, page by page, mapped read-only and executable.
	type seg struct{ addr, size, foff uint64 }
	var segs []seg
	foff := uint64(islandAlign)
	for _, g := range gaps {
		if g.next == g.lo {
			continue
		}
		size := (g.next - g.lo + islandAlign - 1) &^ (islandAlign - 1)
		segs = append(segs, seg{g.lo, size, foff})
		foff += size
	}
	// The mapping table lies in the header's page, after 0x200: past its end it would be the
	// first island's code.
	if len(segs) > (islandAlign-0x200)/32 {
		return fmt.Errorf("CSSC islands: %d gaps used, the header holds %d", len(segs), (islandAlign-0x200)/32)
	}
	out := make([]byte, foff)
	if tls {
		le.PutUint32(out[0x1fc:], tlsCachePatchVersion)
	}
	copy(out, "dyld_v1 idroid-islands")
	le.PutUint32(out[0x10:], 0x200)
	le.PutUint32(out[0x14:], uint32(len(segs)))
	si := 0
	for _, g := range gaps {
		if g.next == g.lo {
			continue
		}
		s := segs[si]
		e := out[0x200+si*32:]
		le.PutUint64(e, s.addr)
		le.PutUint64(e[8:], s.size)
		le.PutUint64(e[16:], s.foff)
		le.PutUint32(e[24:], 5) // max: r-x
		le.PutUint32(e[28:], 5) // init: r-x
		for i, w := range words[g] {
			le.PutUint32(out[s.foff+uint64(i)*4:], w)
		}
		si++
	}
	fmt.Fprintf(os.Stderr, "fwprep: %s: %d islands, %d NOPs, %d left to ikernel (%d KB in %d gaps)\n",
		label, made, nops, left, (foff-islandAlign)>>10, len(segs))
	if len(deferred) > 0 {
		// The trailer lies outside the mapped code. Older kernels ignore it.
		// The loader checks the UUID and each original instruction before
		// applying the software fallback to its private mapping.
		copy(out[0x58:0x68], mainUUID[:])
		copy(out[0x1e0:], "TSDR")
		le.PutUint32(out[0x1e4:], uint32(len(deferred)))
		le.PutUint64(out[0x1e8:], foff)
		for _, site := range deferred {
			out = le.AppendUint64(out, site)
		}
	}
	if tls {
		journal := make(map[string][]islandEdit)
		for path, changes := range edits {
			journal[filepath.Base(path)] = changes
		}
		raw, err := json.Marshal(journal)
		if err != nil {
			return err
		}
		if err := writeFileAtomic(filepath.Join(dir, name+".pending"), raw); err != nil {
			return err
		}
	}
	if err := writeFileAtomic(filepath.Join(dir, name), out); err != nil {
		return err
	}
	if tls {
		return resumeTLS(dir, filepath.Join(dir, name+".pending"))
	}
	for p, changes := range edits {
		if err := mapFile(p, func(b []byte) error {
			for _, change := range changes {
				le.PutUint32(b[change.Off:], change.Word)
			}
			return nil
		}); err != nil {
			return err
		}
	}
	return nil
}

// TPIDR_EL0 holds ikernel's ThreadHost while guest code runs (kernel/entry.S).
// Its tsd word at offset 16 is the independent Darwin thread pointer. No flags
// or other registers change, including x18, which an app may temporarily use.
func tlsIslandCode(w uint32, pc, target uint64) []uint32 {
	rt := w & 31
	return []uint32{
		0xD53BD040 | rt,
		0xF9400800 | rt<<5 | rt,
		branch(target+8, pc+4),
	}
}

// eachCodeSection calls fn with the file offset and size of each instruction section of the
// images whose header is in the executable mapping m, as rewriteCode looks at them (not
// corecrypto's, which checks itself).
func eachCodeSection(b []byte, m mapping, fn func(from, size uint64)) {
	eachNamedCodeSection(b, m, func(_ string, from, size uint64) { fn(from, size) })
}

func eachNamedCodeSection(b []byte, m mapping, fn func(name string, from, size uint64)) {
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		if codeKeep[installName(b, cmds)] {
			continue
		}
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr < m.addr || addr+ssize > m.addr+m.size {
					continue
				}
				fn(installName(b, cmds), m.foff+addr-m.addr, ssize)
			}
		}
	}
}
