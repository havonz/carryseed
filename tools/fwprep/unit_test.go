// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"regexp"
	"testing"
)

func TestPhoneChipIdentity(t *testing.T) {
	defer func() { unitID, unitECID = "", 0 }()
	dt := &dtNode{props: []dtProp{{name: "model", value: []byte(phoneModel)}},
		children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("chosen")},
			{name: "chip-id", placeholder: true}, {name: "unique-chip-id", placeholder: true}}}}}
	unitID = "A1"
	auto := unitFill("unique-chip-id", fills["unique-chip-id"])
	original := unitStamp(stampFor(dt))
	check := func(want []byte) {
		t.Helper()
		r := buildRegistry(dt, false)
		for _, node := range []*regNode{r.children[0], r.children[1].children[0]} {
			chip, _ := node.props.get("chip-id")
			ecid, _ := node.props.get("unique-chip-id")
			if !bytes.Equal(chip.(vData), u32(0x8110)) || !bytes.Equal(ecid.(vData), want) {
				t.Fatalf("%s: chip %x, ECID %x, want %x", node.name, chip, ecid, want)
			}
		}
	}
	check(auto)
	unitECID = 0x00123456789abcde
	check(u64(unitECID))
	if unitStamp(stampFor(dt)) == original {
		t.Fatal("setting the ECID would reuse the old registry")
	}
	unitECID = 0
	check(auto)
	root := t.TempDir()
	tree := filepath.Join(root, "tree")
	if err := os.WriteFile(tree, tinyTree(), 0600); err != nil {
		t.Fatal(err)
	}
	if err := installRegistry(root, tree); err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"123", "0000000000000000", "FFFFFFFFFFFFFFFF", "00000000invalid!"} {
		if err := registryCmd([]string{"-ecid", id, "-root", root}); err == nil {
			t.Errorf("accepted invalid ECID %q", id)
		}
	}
}

func TestUnitsOfAModelDiffer(t *testing.T) {
	defer func() { unitID = "" }()
	names := []string{"serial-number", "mlb-serial-number", "unique-chip-id", "mac-address-wifi0", "mac-address-bluetooth0", "local-mac-address"}
	of := func(unit string) map[string][]byte {
		unitID = unit
		got := map[string][]byte{"uuid": []byte(unitUUID("any"))}
		for _, n := range names {
			got[n] = unitFill(n, fills[n])
			if len(got[n]) != len(fills[n]) {
				t.Errorf("%s: %d bytes, want %d", n, len(got[n]), len(fills[n]))
			}
		}
		return got
	}
	none, a, b, again := of(""), of("A1"), of("B2"), of("A1")
	for n := range a {
		if n != "uuid" && !bytes.Equal(none[n], fills[n]) {
			t.Errorf("%s changed without a unit", n)
		}
		if bytes.Equal(a[n], b[n]) || bytes.Equal(a[n], none[n]) {
			t.Errorf("%s is another unit's: %x", n, a[n])
		}
		if !bytes.Equal(a[n], again[n]) {
			t.Errorf("%s is not the same again", n)
		}
	}
	if !bytes.Equal(a["mac-address-wifi0"], a["local-mac-address"]) || bytes.Equal(a["mac-address-wifi0"], a["mac-address-bluetooth0"]) {
		t.Errorf("addresses: %x %x %x", a["mac-address-wifi0"], a["local-mac-address"], a["mac-address-bluetooth0"])
	}
	if s := cstr(a["serial-number"]); !regexp.MustCompile(`^F2LX[0-9B-Z]{4}0D27$`).MatchString(s) {
		t.Errorf("serial number %q", s)
	}
	if u := string(a["uuid"]); !regexp.MustCompile(`^[0-9A-F]{8}-[0-9A-F]{4}-4[0-9A-F]{3}-[89AB][0-9A-F]{3}-[0-9A-F]{12}$`).MatchString(u) {
		t.Errorf("UUID %q", u)
	}
	unitID = ""
	if got := unitStamp("1\n"); got != "1\n" {
		t.Errorf("stamp %q", got)
	}
}
