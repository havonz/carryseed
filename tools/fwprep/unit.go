// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"fmt"
)

// unitID tells one device from another of its model (`fwprep registry -unit`, the Mac app's name
// for the device). What the factory gives each unit of its own is made from it: the serial
// numbers, the chip's number (and with it the UDID), the network addresses and the platform's UUID.
// Without one, as for every device made before 0.12.5, all units of a model have the same.
var unitID string
var unitECID uint64

// The characters of a serial number: no vowels, which make words, and no I or O.
const serialDigits = "0123456789BCDFGHJKLMNPQRSTVWXYZ"

func unitBytes(what string) [32]byte { return sha256.Sum256([]byte(unitID + "/" + what)) }

// unitFill is what iBoot fills in for `name` on this unit, from what it does on any.
func unitFill(name string, v []byte) []byte {
	if unitID == "" {
		return v
	}
	v = bytes.Clone(v)
	h := unitBytes(name)
	switch name {
	case "serial-number", "mlb-serial-number":
		// The last four say the model: the ones before them are the unit's.
		n := len(cstr(v))
		for i := range 4 {
			if at := n - 8 + i; at >= 0 {
				v[at] = serialDigits[int(h[i])%len(serialDigits)]
			}
		}
	case "unique-chip-id":
		copy(v[:5], h[:5]) // (the high bytes stay: a number of 53 bits)
	case "local-mac-address", "mac-address-wifi0", "mac-address-bluetooth0", "mac-address-ethernet0":
		// Three in a row, told apart by the last digit as they were; the local one is Wi-Fi's.
		h = unitBytes("mac")
		v[3], v[4], v[5] = h[0], h[1], h[2]&0xf0|v[5]
	}
	return v
}

// unitLacks says whether the tree has zeroes, not marked as a placeholder, where this unit has a
// number of its own (the trees of the iPhone 18 Pro's generation, and the watch's).
func unitLacks(p dtProp) bool {
	return unitID != "" && (p.name == "serial-number" || p.name == "unique-chip-id") &&
		len(bytes.Trim(p.value, "\x00")) == 0
}

// unitUUID is the platform's UUID on this unit.
func unitUUID(any string) string {
	if unitID == "" {
		return any
	}
	h := unitBytes("uuid")
	h[6], h[8] = h[6]&0x0f|0x40, h[8]&0x3f|0x80
	return fmt.Sprintf("%X-%X-%X-%X-%X", h[:4], h[4:6], h[6:8], h[8:10], h[10:16])
}

// unitStamp is a registry's stamp for this unit.
func unitStamp(stamp string) string {
	if unitECID != 0 {
		return fmt.Sprintf("%s%s\necid=%016X\n", stamp, unitID, unitECID)
	}
	if unitID == "" {
		return stamp
	}
	return stamp + unitID + "\n"
}
