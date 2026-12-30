// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// TSD1's on-disk interface is shared with tiann/iDroid PR #3605: count,
// subcache UUID, mapping address, then sorted (instruction address << 5 | Rd).
// Capture original MRS instructions before preparation makes them MOVs, so an
// ordinary register move is never mistaken for a thread-pointer read.
func tlsIndexPath(dir string, m mapping) string {
	return filepath.Join(dir, fmt.Sprintf("idroid-tsd-%x", m.addr))
}

func recordTLSIndex(dir string, b []byte, m mapping) error {
	var sites []uint64
	eachCodeSection(b, m, func(from, size uint64) {
		for off := from; off+4 <= from+size; off += 4 {
			if w := le.Uint32(b[off:]); w&mrsTpidrroMask == mrsTpidrro {
				sites = append(sites, (m.addr+off-m.foff)<<5|uint64(w&31))
			}
		}
	})
	sort.Slice(sites, func(i, j int) bool { return sites[i] < sites[j] })
	out := make([]byte, 32)
	copy(out, "TSD1")
	le.PutUint32(out[4:], uint32(len(sites)))
	copy(out[8:24], b[0x58:0x68])
	le.PutUint64(out[24:], m.addr)
	for _, site := range sites {
		out = le.AppendUint64(out, site)
	}
	return writeFileAtomic(tlsIndexPath(dir, m), out)
}

func readTLSIndex(dir string, b []byte, m mapping) (map[uint64]uint32, bool, error) {
	raw, err := os.ReadFile(tlsIndexPath(dir, m))
	if os.IsNotExist(err) {
		return nil, false, nil
	}
	if err != nil {
		return nil, false, err
	}
	if len(raw) < 32 || string(raw[:4]) != "TSD1" ||
		uint64(len(raw)-32) != uint64(le.Uint32(raw[4:]))*8 ||
		!bytes.Equal(raw[8:24], b[0x58:0x68]) || le.Uint64(raw[24:]) != m.addr {
		return nil, false, fmt.Errorf("invalid TLS index for mapping %#x", m.addr)
	}
	sites := make(map[uint64]uint32)
	var previous uint64
	for off := 32; off < len(raw); off += 8 {
		x := le.Uint64(raw[off:])
		pc, rd := x>>5, uint32(x&31)
		if pc < m.addr || pc-m.addr > m.size || m.size-(pc-m.addr) < 4 || pc&3 != 0 ||
			(off > 32 && x <= previous) {
			return nil, false, fmt.Errorf("TLS index site outside mapping or unordered")
		}
		previous = x
		at := m.foff + pc - m.addr
		if at > uint64(len(b))-4 || le.Uint32(b[at:]) != movFromX18|rd {
			return nil, false, fmt.Errorf("TLS index instruction changed at %#x", pc)
		}
		sites[at] = movFromX18 | rd
	}
	return sites, true, nil
}

// Existing caches predate the index. Match the upstream fallback's narrow
// platform ABI scope; application and framework register moves are untouched.
func legacyTLSLibrary(name string) bool {
	// Legacy CoreFoundation __CFGetTSD and Foundation UUID formatting also
	// read TPIDRRO_EL0; the supported Duo cache has 5 and 3 such reads,
	// respectively, and no original MOV-from-x18 in either framework.
	if name == "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation" ||
		name == "/System/Library/Frameworks/Foundation.framework/Foundation" ||
		name == "/usr/lib/libobjc.A.dylib" {
		return true
	}
	const dir = "/usr/lib/system/"
	if !strings.HasPrefix(name, dir) || codeKeep[name] {
		return false
	}
	base := strings.TrimPrefix(name, dir)
	return strings.HasPrefix(base, "lib") && strings.HasSuffix(base, ".dylib") && !strings.Contains(base, "/")
}
