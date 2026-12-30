// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/base64"
	"os"
	"path"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"testing"
)

// Every model of the table has what install, the download and the Mac app read of it.
func TestModelTable(t *testing.T) {
	if len(models.Devices) != len(modelsByID) {
		t.Fatal("a model is listed twice")
	}
	for _, m := range models.Devices {
		gen, ok := models.Generations[m.Generation]
		if !ok {
			t.Errorf("%s: unknown generation %q", m.Identifier, m.Generation)
		}
		if !slices.Contains([]string{"phone", "pad", "watch", "vision", "tv", "home"}, m.Family) {
			t.Errorf("%s: family %q", m.Identifier, m.Family)
		}
		for family, prefix := range map[string]string{"phone": "iPhone", "pad": "iPad", "watch": "Watch", "vision": "RealityDevice", "tv": "AppleTV", "home": "HomeAccessory"} {
			if (m.Family == family) != strings.HasPrefix(m.Identifier, prefix) {
				t.Errorf("%s: family %q does not match the identifier", m.Identifier, m.Family)
			}
		}
		if m.Name == "" || m.Board == "" || m.OS.Name == "" || m.OS.Version == "" || m.OS.Build == "" {
			t.Errorf("%s: a name is missing", m.Identifier)
		}
		landscape := m.Family == "vision" || m.Family == "tv" || m.Family == "home" // or square
		if p := m.Panel; p.Width <= 0 || p.Height <= 0 || (!landscape && p.Height <= p.Width) || p.PPI < 100 || (p.Scale != 2 && p.Scale != 3) {
			t.Errorf("%s: panel %+v", m.Identifier, p)
		}
		if o := m.OTA; o != nil {
			// A model of an OTA update in place of an IPSW: downloaded whole, checked by its SHA-1.
			sha, err := base64.StdEncoding.DecodeString(o.SHA1)
			if !strings.HasPrefix(o.URL, "https://updates.cdn-apple.com/") || !strings.HasSuffix(o.URL, ".aea") ||
				o.Size < 1<<30 || err != nil || len(sha) != 20 || m.IPSW.URL != "" || m.Family != "tv" {
				t.Errorf("%s: OTA %+v", m.Identifier, o)
			}
			if want := otaDeviceTreeDir + "DeviceTree." + strings.ToLower(m.Board) + ".im4p"; o.DeviceTree.Name != want || o.DeviceTree.Size == 0 {
				t.Errorf("%s: device tree %+v, want %q for its board", m.Identifier, o.DeviceTree, want)
			}
			if f := firmwares[m.Identifier]; f.members() != nil || f.ota != path.Base(o.URL) || f.cryptexImage != "" {
				t.Errorf("%s: install reads %+v", m.Identifier, f)
			}
			if m.Capabilities.Packages || m.Generation != "arm64e" {
				t.Errorf("%s: packages, or a generation it was not tested on", m.Identifier)
			}
			continue
		}
		tree := m.IPSW.DeviceTree
		if !strings.HasPrefix(m.IPSW.URL, "https://updates.cdn-apple.com/") || !strings.HasSuffix(m.IPSW.URL, "_Restore.ipsw") {
			t.Errorf("%s: IPSW address %q", m.Identifier, m.IPSW.URL)
		}
		if want := deviceTreeDir + "DeviceTree." + strings.ToLower(m.Board) + ".im4p"; tree.Name != want {
			t.Errorf("%s: device tree %q, want %q for its board", m.Identifier, tree.Name, want)
		}
		if tree.Size == 0 || tree.Packed == 0 || tree.Size > 1<<20 {
			t.Errorf("%s: device tree sizes %d, %d", m.Identifier, tree.Packed, tree.Size)
		}
		// The members are stored but for the tree, so the IPSW is larger than they are.
		sum := tree.Packed + m.IPSW.System.Size
		names := []string{m.IPSW.System.Name}
		for _, part := range []*modelMember{m.IPSW.Cryptex, m.IPSW.Exclave} {
			if part != nil {
				sum += part.Size
				names = append(names, part.Name)
			}
		}
		members := len(names) + 1
		if a := m.IPSW.AppCryptex; a != nil {
			members++
			if !strings.HasSuffix(a.Name, ".dmg") || a.Packed == 0 || a.Packed >= a.Size {
				t.Errorf("%s: App cryptex %+v", m.Identifier, *a)
			}
		}
		if (m.IPSW.AppCryptex != nil) != (m.IPSW.Cryptex != nil) {
			t.Errorf("%s: an App cryptex comes with an OS cryptex", m.Identifier)
		}
		for _, name := range names {
			if (!strings.HasSuffix(name, ".dmg.aea") && !strings.HasSuffix(name, ".dmg")) || strings.Contains(name, "/") {
				t.Errorf("%s: member %q", m.Identifier, name)
			}
		}
		slices.Sort(names)
		if len(slices.Compact(names)) != len(names) || m.IPSW.System.Size == 0 || int64(sum) >= m.IPSW.Size {
			t.Errorf("%s: members %v of %d bytes in an IPSW of %d", m.Identifier, names, sum, m.IPSW.Size)
		}
		systemCache := slices.Contains([]string{"watch", "vision", "home"}, m.Family) || (m.Family == "phone" && strings.HasPrefix(m.OS.Version, "15."))
		if systemCache != (m.IPSW.Cryptex == nil) {
			t.Errorf("%s: unexpected OS cryptex layout", m.Identifier)
		}
		x1 := m.Generation == x1Generation
		if x1 != (m.IPSW.Exclave != nil) || len(gen.CPUFeatures) != 0 || (x1 && m.ChipID != 0x8160) {
			t.Errorf("%s: expected ExclaveOS and T8160 for x1 and no extra CPU requirements", m.Identifier)
		}
		if got := len(firmwares[m.Identifier].members()); got != members {
			t.Errorf("%s: install reads %d members, the table has %d", m.Identifier, got, members)
		}
		// Packages: where a package manager was run. The plain arm64e iPhones (the iPhone 14
		// Plus's cache is laid out as the iPhone 14's), since 0.9.3 the iPhone Duo and the two
		// iPads, and since 0.12.3 the iPhone 18 Pro.
		tested := map[string]bool{"iPhone19,2": true, "iPhone19,4": true, "iPad14,1": true, "iPad16,8": true}
		if c := m.Capabilities; c.Packages && !tested[m.Identifier] && (m.Family != "phone" || m.Generation != "arm64e") {
			t.Errorf("%s: packages are for the models they were tested on", m.Identifier)
		}
		// Every system installs apps (tests/devices).
		if !m.Capabilities.AppInstall {
			t.Errorf("%s: takes no apps", m.Identifier)
		}
	}
	// Models that share an IPSW differ by the tree alone.
	pro, max := modelsByID["iPhone19,2"], modelsByID["iPhone19,3"]
	if pro.IPSW.URL != max.IPSW.URL || pro.IPSW.System != max.IPSW.System || pro.IPSW.DeviceTree == max.IPSW.DeviceTree ||
		pro.BoardID == max.BoardID {
		t.Error("iPhone19,2 and iPhone19,3 share an IPSW and differ by tree and board")
	}
}

// What install read of each firmware before there was a table, and the App cryptex since.
func TestTableKeepsTheFirmwares(t *testing.T) {
	phone := firmwareSet{11435790353, "141-10327-223.dmg.aea", 8388608000, "141-09773-235.dmg.aea", 2415919104, "141-08824-252.dmg", 16777216, "DeviceTree.d27ap.im4p", 51568, ipswMember{}, "", 0}
	if modelsByID[phoneDevice].OS.Build == "23G90" {
		phone = firmwareSet{10412396442, "094-95912-090.dmg.aea", 7784628224, "094-96468-092.dmg.aea", 2013265920, "094-96441-094.dmg", 14680064, "DeviceTree.d27ap.im4p", 51387, ipswMember{}, "", 0}
	}
	for device, want := range map[string]firmwareSet{
		phoneDevice: phone,
		duoDevice:   {13445557143, "141-28898-100.dmg.aea", 9529458688, "141-28400-104.dmg.aea", 2415919104, "141-28395-112.dmg", 16777216, "DeviceTree.v68ap.im4p", 74522, ipswMember{"141-27521-110.dmg.aea", 553648128, true}, "", 0},
		"Watch7,1":  {5578255034, "141-08453-168.dmg.aea", 5033164800, "", 0, "", 0, "DeviceTree.n207sap.im4p", 39613, ipswMember{}, "", 0},
		"iPad14,1":  {11076975641, "141-10472-224.dmg.aea", 8053063680, "141-09336-234.dmg.aea", 2415919104, "141-08824-252.dmg", 16777216, "DeviceTree.j310ap.im4p", 40079, ipswMember{}, "", 0},
		"iPad16,8":  {12000689504, "141-10157-224.dmg.aea", 8724152320, "141-08647-234.dmg.aea", 2415919104, "141-08824-252.dmg", 16777216, "DeviceTree.j707ap.im4p", 50435, ipswMember{}, "", 0},
		"AppleTV14,1": {deviceTree: "DeviceTree.j255ap.im4p", deviceTreeSize: 30693,
			ota: "e5684ea174d0f327dbd3b8ecb297520eb0aa24f6d6d0a79facce1273800e80b3.aea", otaSize: 4966055936},
	} {
		if got := firmwares[device]; got != want {
			t.Errorf("%s: %+v, want %+v", device, got, want)
		}
	}
	for model, want := range map[string][3]int{
		duoDevice: {1398, 2034, 460}, "Watch7,1": {352, 430, 326}, "iPad14,1": {1488, 2266, 326},
		"iPad14,2": {1488, 2266, 326}, "Watch7,5": {410, 502, 338}, "iPad16,8": {1640, 2360, 264},
	} {
		if got, _ := panelFor(model); got != want {
			t.Errorf("%s: panel %v, want %v", model, got, want)
		}
	}
	// What the registry fills in for a watch and an iPad is the table's.
	if w := modelsByID["Watch7,1"]; !bytes.Equal(watchFills["chip-id"], u32(w.ChipID)) || !bytes.Equal(watchFills["board-id"], u32(w.BoardID)) {
		t.Error("the watch's chip and board differ from the table's")
	}
	if p := modelsByID["iPad14,1"]; !bytes.Equal(padFills["board-id"], u32(p.BoardID)) {
		t.Error("the iPad's board differs from the table's")
	}
}

// The phones of the iPhone Duo's generation get what the Duo's tree gets for its
// generation: chip and board in chosen, the generation's stamp, an identity with a panel.
func TestGenerationOfATree(t *testing.T) {
	tree := func(model string) *dtNode {
		return &dtNode{
			props:    []dtProp{{name: "model", value: []byte(model + "\x00")}, {name: "target-type", value: []byte("T\x00")}},
			children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("chosen\x00")}}}},
		}
	}
	chosen := func(model string) vDict {
		for _, n := range buildRegistry(tree(model), false).children[1].children {
			if n.name == "chosen" {
				return n.props
			}
		}
		t.Fatalf("%s: no chosen", model)
		return nil
	}
	for _, m := range models.Devices {
		props := chosen(m.Identifier)
		chip, i := props.get("chip-id")
		board, _ := props.get("board-id")
		x1 := m.Generation == x1Generation
		if x1 != (i >= 0) {
			t.Errorf("%s: chip-id in chosen: %v", m.Identifier, i >= 0)
		}
		if x1 && (!bytes.Equal([]byte(chip.(vData)), u32(m.ChipID)) || !bytes.Equal([]byte(board.(vData)), u32(m.BoardID))) {
			t.Errorf("%s: chip %v, board %v", m.Identifier, chip, board)
		}
		want := map[string]string{"phone": registryVersion, "pad": padRegistryVersion, "watch": watchRegistryVersion, "vision": visionRegistryVersion, "tv": tvRegistryVersion, "home": homeRegistryVersion}[m.Family]
		if x1 {
			want = x1RegistryVersion
		}
		if got := stampFor(tree(m.Identifier)); got != want {
			t.Errorf("%s: stamp %q, want %q", m.Identifier, got, want)
		}

		dir := t.TempDir()
		if err := writeIdentity(dir, tree(m.Identifier), systemVersion{}); err != nil {
			t.Fatal(err)
		}
		identity, err := os.ReadFile(filepath.Join(dir, identityFile))
		if m.Identifier == phoneModel {
			if !os.IsNotExist(err) {
				t.Errorf("%s: an identity was written", m.Identifier)
			}
			continue
		}
		lines := strings.Split(string(identity), "\n")
		for _, line := range []string{"machine=" + m.Identifier, "panel_width=" + strconv.Itoa(m.Panel.Width),
			"panel_height=" + strconv.Itoa(m.Panel.Height), "panel_ppi=" + strconv.Itoa(m.Panel.PPI)} {
			if !slices.Contains(lines, line) {
				t.Errorf("%s: identity lacks %s", m.Identifier, line)
			}
		}
	}
}

// A tree with plain zeroes for chosen's chip and board numbers (the iPad Air's, J707AP) gets
// the table's, with the iPad's fuse state and scale and its own numbers for what iBoot
// fills in; a tree with placeholders there (the iPad mini's) keeps the fills.
func TestPlainZeroesTakeTheTablesNumbers(t *testing.T) {
	tree := func(model string, placeholder bool) *dtNode {
		return &dtNode{
			props: []dtProp{{name: "model", value: []byte(model + "\x00")},
				{name: "regulatory-model-number", value: make([]byte, 32), placeholder: true}},
			children: []*dtNode{{props: []dtProp{{name: "name", value: []byte("chosen\x00")},
				{name: "chip-id", value: u32(0), placeholder: placeholder},
				{name: "board-id", value: u32(0), placeholder: placeholder}}}},
		}
	}
	read := func(model string, placeholder bool) (root, chosen vDict) {
		tree := buildRegistry(tree(model, placeholder), false).children[1]
		for _, n := range tree.children {
			if n.name == "chosen" {
				return tree.props, n.props
			}
		}
		t.Fatalf("%s: no chosen", model)
		return nil, nil
	}
	number := func(d vDict, key string) uint32 {
		v, i := d.get(key)
		if i < 0 {
			t.Fatalf("no %s", key)
		}
		return le.Uint32(v.(vData))
	}
	air := modelsByID["iPad16,8"]
	root, chosen := read("iPad16,8", false)
	if air.ChipID != 0x8132 || number(chosen, "chip-id") != air.ChipID || number(chosen, "board-id") != air.BoardID {
		t.Errorf("iPad Air: chip %#x, board %#x", number(chosen, "chip-id"), number(chosen, "board-id"))
	}
	if number(chosen, "display-scale") != 2 || number(chosen, "effective-production-status-ap") != 0 ||
		number(chosen, "certificate-production-status") != 1 {
		t.Error("iPad Air: not the iPad's scale and fuse state")
	}
	if v, _ := root.get("regulatory-model-number"); !bytes.Equal(v.(vData), []byte("A3459\x00")) {
		t.Errorf("iPad Air: regulatory model %q", v)
	}
	root, chosen = read("iPad14,1", true)
	if number(chosen, "chip-id") != 0x8110 || number(chosen, "board-id") != 4 {
		t.Errorf("iPad mini: chip %#x, board %#x", number(chosen, "chip-id"), number(chosen, "board-id"))
	}
	if v, _ := root.get("regulatory-model-number"); !bytes.Equal(v.(vData), []byte("A2567\x00")) {
		t.Errorf("iPad mini: regulatory model %q", v)
	}
	// A phone's tree with placeholders keeps the phone's fills after the Air's registry.
	if _, chosen = read("iPhone14,7", true); number(chosen, "chip-id") != 0x8110 || number(chosen, "board-id") != 0x0E {
		t.Errorf("iPhone 14: chip %#x, board %#x", number(chosen, "chip-id"), number(chosen, "board-id"))
	}
}

// guest/camera/provider.m reads the D27 profile on every device: a model the table gives a
// camera has its own profile's copy there, and a model without one (the iPhone 18 Pro Max) not.
func TestCameraProfileCopyFollowsTheTable(t *testing.T) {
	for model, want := range map[string]bool{"iPhone14,8": true, "iPhone19,2": true, "iPhone19,3": false, duoDevice: true} {
		root := t.TempDir()
		own := filepath.Join(root, "System/Library/PrivateFrameworks/CMCapture.framework/T/AVCaptureSession.plist")
		if err := os.MkdirAll(filepath.Dir(own), 0755); err != nil {
			t.Fatal(err)
		}
		var devices []any
		for _, name := range []string{"Back Camera", "Front Camera"} {
			devices = append(devices, map[string]any{"uniqueName": name,
				"MultiStream": map[string]any{"AVCaptureSessionPresets": map[string]any{"Common": map[string]any{}, "Photo": map[string]any{}}}})
		}
		if err := writePlist(own, map[string]any{"AVCaptureDevices": devices}); err != nil {
			t.Fatal(err)
		}
		dir := filepath.Join(root, registryDir)
		if err := os.MkdirAll(dir, 0755); err != nil {
			t.Fatal(err)
		}
		dt := &dtNode{props: []dtProp{{name: "model", value: []byte(model)}, {name: "target-type", value: []byte("T")}}}
		if err := writeRegistry(dir, dt, nil); err != nil {
			t.Fatal(err)
		}
		module, caps := filepath.Join(t.TempDir(), "provider"), filepath.Join(t.TempDir(), "caps.json")
		os.WriteFile(module, []byte("provider"), 0644)
		os.WriteFile(caps, []byte(`{"Back Camera":{"width":1280,"height":720},"Front Camera":{"width":1280,"height":720}}`), 0644)
		if err := cameraCmd([]string{root, module, caps}); err != nil {
			t.Fatalf("%s: %v", model, err)
		}
		_, err := os.Stat(filepath.Join(root, cameraProfile))
		if (err == nil) != want {
			t.Errorf("%s: the provider's D27 copy: %v, want %v", model, err == nil, want)
		}
	}
}

func TestPhoneUsesInstalledOS(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "System/Library/Caches/idroid")
	core := filepath.Join(root, "System/Library/CoreServices")
	for _, folder := range []string{dir, core} {
		if err := os.MkdirAll(folder, 0755); err != nil {
			t.Fatal(err)
		}
	}
	version := []byte(`<plist version="1.0"><dict><key>ProductVersion</key><string>26.6.2</string><key>ProductBuildVersion</key><string>23G90</string></dict></plist>`)
	if err := os.WriteFile(filepath.Join(core, "SystemVersion.plist"), version, 0644); err != nil {
		t.Fatal(err)
	}
	tree := &dtNode{props: []dtProp{{name: "model", value: []byte(phoneModel)}}}
	if err := writeRegistry(dir, tree, nil); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(filepath.Join(dir, identityFile))
	if err != nil {
		t.Fatal(err)
	}
	for _, v := range []string{"os_version=26.6.2", "os_build=23G90", "os_release=25.6.0"} {
		if !slices.Contains(strings.Split(string(b), "\n"), v) {
			t.Errorf("expected %s in phone identity", v)
		}
	}

	registry, err := readRegistry(filepath.Join(dir, registryFile))
	if err != nil {
		t.Fatal(err)
	}
	props, _ := registry.(vDict).get("props")
	build, _ := props.(vDict).get("IOKitBuildVersion")
	if build != vStr("Darwin Kernel Version 25.6.0") || !bytes.Contains(b, []byte("kern_version=Darwin Kernel Version 25.6.0:")) {
		t.Errorf("kernel version disagrees with 23G90: IOKit %v, identity %s", build, b)
	}

	status := filepath.Join(root, "status")
	if err := os.WriteFile(status, nil, 0644); err != nil {
		t.Fatal(err)
	}
	if err := jbVirtualPackages(root, status, "iphoneos-arm64"); err != nil {
		t.Fatal(err)
	}
	packages, err := os.ReadFile(status)
	if err != nil {
		t.Fatal(err)
	}
	if bytes.Count(packages, []byte("Version: 26.6.2\n")) != 2 {
		t.Error("dpkg does not report the installed iOS version")
	}
}

func TestPhoneBuildSelection(t *testing.T) {
	for _, tc := range []struct {
		build, version, member string
		direct                 bool
	}{
		{"24B156", "27.2.1", "141-10327-223.dmg.aea", true},
		{"23G90", "26.6.2", "094-95912-090.dmg.aea", true},
		{"22G100", "18.6.2", "043-19442-102.dmg.aea", true},
		{"21H16", "17.7", "044-17846-018.dmg", false},
		{"20G81", "16.6.1", "096-57494-082.dmg", false},
	} {
		phone := *modelsByID[phoneDevice]
		if !phone.selectBuild(tc.build) || phone.OS.Version != tc.version || phone.IPSW.System.Name != tc.member || phone.Board != "D27AP" {
			t.Errorf("wrong model for %s", tc.build)
		}
		parts := phone.firmware().members()
		if parts[len(parts)-2].stored != tc.direct {
			t.Errorf("wrong cryptex compression for %s", tc.build)
		}
	}
	phone := *modelsByID[phoneDevice]
	if phone.selectBuild("19G82") {
		t.Error("accepted another model's firmware")
	}
}
