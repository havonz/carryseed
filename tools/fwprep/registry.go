// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"hash/fnv"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/blacktop/lzfse-cgo"
)

// The IOKit registry ikernel serves (System/Library/Caches/idroid/registry.bin): the
// device's own DeviceTree, as iBoot hands it to XNU with placeholders filled in, in the
// IODeviceTree plane, and the IOService plane's services the system looks up (AMFI,
// IOResources, power, storage, input, the display). ikernel reads it (kernel/iokit.cpp).
//
// Output: OSSerializeBinary of a node tree; each node is a dictionary
//   {"name", "class", "chain" (classes, most derived first), "id",
//    "planes" (1 IOService, 2 IODeviceTree), "props", "children"}

// ---- values: what OSSerializeBinary has, in an order that is kept ----

type kv struct {
	k string
	v value
}

type value interface{}

type (
	vStr   string
	vData  []byte
	vNum   uint64 // 64-bit
	vU32   uint64 // 32-bit
	vBool  bool
	vArray []value
	vDict  []kv
)

func (d vDict) get(k string) (value, int) {
	for i, e := range d {
		if e.k == k {
			return e.v, i
		}
	}
	return nil, -1
}

// set replaces a key where it is (as a Python dict does) or appends it.
func (d *vDict) set(k string, v value) {
	if _, i := d.get(k); i >= 0 {
		(*d)[i].v = v
		return
	}
	*d = append(*d, kv{k, v})
}

func (d *vDict) del(k string) {
	if _, i := d.get(k); i >= 0 {
		*d = append((*d)[:i], (*d)[i+1:]...)
	}
}

// ---- the DeviceTree (flattened, as in XNU's pexpert/DeviceTree) ----

type dtProp struct {
	name        string
	value       []byte
	placeholder bool
}

type dtNode struct {
	props    []dtProp
	children []*dtNode
}

func (n *dtNode) prop(name string) ([]byte, bool) {
	for _, p := range n.props {
		if p.name == name {
			return p.value, true
		}
	}
	return nil, false
}

func parseDT(b []byte) (*dtNode, error) {
	var node func(off int) (*dtNode, int, error)
	node = func(off int) (*dtNode, int, error) {
		if off+8 > len(b) {
			return nil, 0, fmt.Errorf("short device tree")
		}
		nprops, nchildren := int(le.Uint32(b[off:])), int(le.Uint32(b[off+4:]))
		off += 8
		n := &dtNode{}
		for i := 0; i < nprops; i++ {
			if off+36 > len(b) {
				return nil, 0, fmt.Errorf("short device tree")
			}
			name := string(bytes.SplitN(b[off:off+32], []byte{0}, 2)[0])
			length := le.Uint32(b[off+32:])
			placeholder := length&0x80000000 != 0
			length &= 0x7FFFFFFF
			if off+36+int(length) > len(b) {
				return nil, 0, fmt.Errorf("short device tree")
			}
			n.props = append(n.props, dtProp{name, b[off+36 : off+36+int(length)], placeholder})
			off += 36 + int((length+3)&^3)
		}
		for i := 0; i < nchildren; i++ {
			c, next, err := node(off)
			if err != nil {
				return nil, 0, err
			}
			n.children = append(n.children, c)
			off = next
		}
		return n, off, nil
	}
	n, _, err := node(0)
	return n, err
}

// im4pPayload is the payload of an IM4P (DER), LZFSE-decompressed where it is compressed.
func im4pPayload(b []byte) ([]byte, error) {
	// SEQUENCE { IA5String "IM4P", IA5String type, IA5String description, OCTET STRING
	// payload, [SEQUENCE { INTEGER algorithm, INTEGER size }] }
	header := func(p int) (tag byte, start, end int, err error) {
		if p+2 > len(b) {
			return 0, 0, 0, fmt.Errorf("short IM4P")
		}
		tag = b[p]
		l := int(b[p+1])
		start = p + 2
		if l&0x80 != 0 {
			n := l & 0x7F
			if n > 4 || start+n > len(b) {
				return 0, 0, 0, fmt.Errorf("bad IM4P length")
			}
			l = 0
			for i := 0; i < n; i++ {
				l = l<<8 | int(b[start+i])
			}
			start += n
		}
		if start+l > len(b) {
			return 0, 0, 0, fmt.Errorf("short IM4P")
		}
		return tag, start, start + l, nil
	}
	tag, p, end, err := header(0)
	if err != nil || tag != 0x30 {
		return nil, fmt.Errorf("not an IM4P")
	}
	var fields [][]byte
	var tags []byte
	for p < end {
		t, s, e, err := header(p)
		if err != nil {
			return nil, err
		}
		fields, tags = append(fields, b[s:e]), append(tags, t)
		p = e
	}
	if len(fields) < 4 || string(fields[0]) != "IM4P" || tags[3] != 0x04 {
		return nil, fmt.Errorf("not an IM4P")
	}
	payload := fields[3]
	if bytes.HasPrefix(payload, []byte("bvx")) {
		out := lzfse.DecodeBuffer(payload)
		if len(out) == 0 {
			return nil, fmt.Errorf("cannot decompress the IM4P payload")
		}
		return out, nil
	}
	return payload, nil
}

// ---- the registry ----

type regNode struct {
	name, class string
	chain       []string
	planes      uint64
	props       vDict
	id          uint64
	children    []*regNode
}

// Values iBoot would fill in from syscfg; anything else left as a placeholder is dropped.
var fills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NN0D27\x00"),
	"mlb-serial-number":       []byte("C07D27000000000AB\x00"),
	"region-info":             []byte("CH/A\x00"),
	"model-number":            []byte("MPUX3\x00"),
	"regulatory-model-number": []byte("A2649\x00"),
	"config-number":           make([]byte, 16),
	"unique-chip-id":          u64(0x001A2B3C4D5E6F70),
	"chip-id":                 u32(0x8110),
	"board-id":                u32(0x0E),
	"mac-address-wifi0":       {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01},
	"mac-address-bluetooth0":  {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x02},
	"mac-address-ethernet0":   {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x03},
	"local-mac-address":       {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01},
}

// Properties XNU adds to device tree nodes at boot.
var added = map[string][]kv{
	"sep": {{"sepfw-loaded", vData(u32(1))}},
	"chosen": {
		// iBoot writes the panel's UI scale here (3: @3x, 390 x 844 points on this panel);
		// MobileGestalt's main-screen-scale and with it every UIKit size come from it.
		{"display-scale", vData(u32(3))},
	},
}

// The phone's alone, set by buildRegistry for the phone's tree.
var phoneAdded = map[string][]kv{
	"chosen": {
		// The fuse state iBoot reports. The template has zeros; this is a production-fused
		// device that has been demoted (certificate production/secure, effective AP
		// production status 0). It is the closest real state to this environment, where
		// nothing enforces the secure boot chain, and it is the one in which the firmware
		// itself skips activation (mobileactivationd "hactivates"): there is no SEP identity
		// or baseband to activate, and without it SpringBoard treats the device as bricked
		// and stays in Setup.
		{"certificate-production-status", vData(u32(1))},
		{"certificate-security-mode", vData(u32(1))},
		{"effective-production-status-ap", vData(u32(0))},
		{"effective-production-status-sep", vData(u32(1))},
		{"effective-security-mode-ap", vData(u32(1))},
		{"effective-security-mode-sep", vData(u32(1))},
	},
}

// What differs on a watch (Watch7,1: S9, board 8): the chip, and a panel at @2x. Set by
// buildRegistry for the tree it is given. The watch's tree keeps the fuse state its template has:
// the phone's stands in for an activation a phone needs before SpringBoard shows its Home Screen,
// and nothing of a watch's boot here was found to need one (its setup is pairing, which the
// firmware's own ForceNoBuddy leaves out: data.go).
var watchFills = map[string][]byte{
	"chip-id":                 u32(0x8310),
	"board-id":                u32(0x08),
	"regulatory-model-number": []byte("A2978\x00"),
}

const watchPlatform = "t8310\x00"

var watchAdded = map[string][]kv{
	"chosen": {{"display-scale", vData(u32(2))}},
	// iBoot's name for the chip, zeroes in the tree.
	"device-tree": {{"platform-name", vData([]byte(watchPlatform))}},
}

// What differs on an iPad (iPad14,1, the iPad mini of the 6th generation, Wi-Fi: the phone's
// chip on board 4): what iBoot would fill in of its own, and a panel at @2x. Its fuse state
// is the phone's, for the phone's reason: it has SpringBoard, and an activation to be past.
var padFills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NN0J31\x00"),
	"mlb-serial-number":       []byte("C07J31000000000AB\x00"),
	"region-info":             []byte("LL/A\x00"),
	"model-number":            []byte("MK7M3\x00"),
	"regulatory-model-number": []byte("A2567\x00"),
	"board-id":                u32(0x04),
}

// The iPad Air 11-inch (M4), Wi-Fi (iPad16,8, J707AP): what iBoot would fill in of its own
// (A3459 and MH304 are the numbers it is sold under; the serials stand for ones). Its chip
// and board numbers are not placeholders in its tree: tableNumbers.
var airFills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NNJ707\x00"),
	"mlb-serial-number":       []byte("C07J70700000000AB\x00"),
	"region-info":             []byte("LL/A\x00"),
	"model-number":            []byte("MH304\x00"),
	"regulatory-model-number": []byte("A3459\x00"),
}

// What iBoot would fill in on an iPad other than the mini, by model.
var padFillsByModel = map[string]map[string][]byte{"iPad16,8": airFills}

func padAdded() map[string][]kv {
	chosen := append([]kv{}, phoneAdded["chosen"]...)
	return map[string][]kv{"chosen": append(chosen, kv{"display-scale", vData(u32(2))})}
}

// Apple Vision Pro (RealityDevice14,1, N301AP, M2 T8112, board 0x42):
// what iBoot would fill in of its own (A2117 and MQL83 are the numbers it is sold under;
// the serials stand for ones), plus a virtual display product-id override below.
var visionFills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NN301A\x00"),
	"mlb-serial-number":       []byte("C07N30100000000AB\x00"),
	"region-info":             []byte("LL/A\x00"),
	"model-number":            []byte("MQL83\x00"),
	"regulatory-model-number": []byte("A2117\x00"),
	"chip-id":                 u32(0x8112),
	"board-id":                u32(0x42),
}

// 20-byte /product/product-id hardware identifier (Base64 "Z/7NpsIWJyzM76tqwMpW0t8Ep6E=").
//
// Why the device tree's own product-id cannot boot to a display: DeviceTree.n301ap.im4p carries
// physical N301AP's product-id, which selects the headset's physical R1 stereo OLED pipeline;
// without an R1 coprocessor wakeboardd aborts instead of opening IOMobileFramebuffer.
//
// Provenance: this 20-byte identifier was previously documented for visionOS virtual display
// bring-up in vphone-cli (commit 30015af1, CustomFirmwarePostRestoreDeviceTree.swift) and
// verified on RealityDevice14,1 visionOS 27.2.1 (24N124). It is the opaque hardware-identity
// token mapped by libMobileGestalt to visionOS's built-in V201 virtual HMD display profile
// (entry 0x90532c43, flags=1), which routes wakeboardd to its IOMobileFramebuffer / WBDisplayTap
// virtual display path. It is an interface identifier like chip-id/board-id, not a key or code.
var visionVirtualProductID = []byte{
	0x67, 0xfe, 0xcd, 0xa6, 0xc2, 0x16, 0x27, 0x2c, 0xcc, 0xef,
	0xab, 0x6a, 0xc0, 0xca, 0x56, 0xd2, 0xdf, 0x04, 0xa7, 0xa1,
}

func visionAdded() map[string][]kv {
	chosen := append([]kv{}, phoneAdded["chosen"]...)
	chosen = append(chosen, kv{"display-scale", vData(u32(2))})
	return map[string][]kv{
		"chosen":  chosen,
		"product": {{"product-id", vData(visionVirtualProductID)}},
	}
}

// Apple TV 4K, 3rd generation (AppleTV14,1, J255AP, A15 T8110, board 2): what iBoot would
// fill in of its own (A2737 and MN873 are the numbers it is sold under; the serials stand for
// ones). Its one display is a television's, at @2x: a 4K picture of a 1080-point interface.
var tvFills = map[string][]byte{
	"serial-number":           []byte("F2LXJ0NNJ255\x00"),
	"mlb-serial-number":       []byte("C07J25500000000AB\x00"),
	"region-info":             []byte("LL/A\x00"),
	"model-number":            []byte("MN873\x00"),
	"regulatory-model-number": []byte("A2737\x00"),
	"chip-id":                 u32(0x8110),
	"board-id":                u32(0x02),
}

func tvAdded() map[string][]kv {
	chosen := append([]kv{}, phoneAdded["chosen"]...)
	return map[string][]kv{"chosen": append(chosen, kv{"display-scale", vData(u32(2))})}
}

// Apple HomeView, the tabletop one (HomeAccessory17,1, J490AP, A18 T8140, board 2): a tvOS with a
// touch screen of its own at @2x and no remote. (This model's registry, with the User volume
// below, is from tiann/iDroid#4356.)
var homeFills = map[string][]byte{
	"serial-number":     []byte("H0MEV1EWJ490\x00"),
	"mlb-serial-number": []byte("C07J49000000000AB\x00"),
	"region-info":       []byte("LL/A\x00"),
	"chip-id":           u32(0x8140),
	"board-id":          u32(0x02),
}

func isHomeModel(model string) bool { return strings.HasPrefix(model, "HomeAccessory") }

// tableNumbers is chosen's chip-id and board-id from the table (devices.json), for a tree
// that leaves them to nobody: zeroes without the placeholder flag that marks what iBoot
// fills in (the trees of the x1 generation, V68AP, V63AP and V64AP, and J707AP's), where
// the phone's and the iPad mini's have placeholders (fills, padFills).
func tableNumbers(dt *dtNode, model string) []kv {
	m := modelsByID[model]
	if m == nil {
		return nil
	}
	if m.Generation != x1Generation {
		plain := false
		for _, c := range dt.children {
			if n, _ := c.prop("name"); cstr(n) != "chosen" {
				continue
			}
			for _, p := range c.props {
				if p.name == "chip-id" {
					plain = !p.placeholder && len(p.value) == 4 && le.Uint32(p.value) == 0
				}
			}
		}
		if !plain {
			return nil
		}
	}
	return []kv{{"chip-id", vData(u32(m.ChipID))}, {"board-id", vData(u32(m.BoardID))}}
}

var deviceFills map[string][]byte
var deviceAdded map[string][]kv

// Nodes left out: hardware whose absence the system handles (xART: no gigalocker, no SEP
// object storage).
var removed = map[string]bool{"xART": true}

func u32(v uint32) []byte { return binary.LittleEndian.AppendUint32(nil, v) }
func u64(v uint64) []byte { return binary.LittleEndian.AppendUint64(nil, v) }

func cstr(b []byte) string { return string(bytes.SplitN(b, []byte{0}, 2)[0]) }

var base = []string{"IOService", "IORegistryEntry", "OSObject"}

func cat(a []string, b ...string) []string { return append(append([]string{}, b...), a...) }

type ids struct{ next uint64 }

func (i *ids) take() uint64 { i.next++; return i.next - 1 }

func dtToNodes(n *dtNode, id *ids) *regNode {
	var props vDict
	for _, p := range n.props {
		if p.placeholder || unitLacks(p) {
			if f, ok := deviceFills[p.name]; ok {
				props.set(p.name, vData(unitFill(p.name, f)))
			} else if f, ok := fills[p.name]; ok {
				props.set(p.name, vData(unitFill(p.name, f)))
			}
			continue
		}
		props.set(p.name, vData(p.value))
	}
	name := "device-tree"
	if v, ok := n.prop("name"); ok && cstr(v) != "" {
		name = cstr(v)
	}
	for _, e := range added[name] {
		props.set(e.k, e.v)
	}
	for _, e := range deviceAdded[name] {
		props.set(e.k, e.v)
	}
	r := &regNode{name: name, class: "IOService", chain: []string{"IOService", "IORegistryEntry", "OSObject"},
		planes: 2, props: props, id: id.take()}
	for _, c := range n.children {
		v, _ := c.prop("name")
		if removed[cstr(v)] {
			continue
		}
		r.children = append(r.children, dtToNodes(c, id))
	}
	return r
}

func service(name, cls string, chain []string, props vDict, id *ids) *regNode {
	p := vDict{{"IOClass", vStr(cls)}, {"IOProviderClass", vStr("IOResources")},
		{"IOMatchCategory", vStr(cls)}, {"IOUserClientClass", vStr(cls + "UserClient")}}
	for _, e := range props {
		p.set(e.k, e.v)
	}
	return &regNode{name: name, class: cls, chain: cat(chain, cls), planes: 1, props: p, id: id.take()}
}

func strs(s ...string) vArray {
	var a vArray
	for _, x := range s {
		a = append(a, vStr(x))
	}
	return a
}

// volumeUUID stands for a volume's UUID: made from the BSD name, the same every time.
func volumeUUID(bsd string) string {
	h := fnv.New32a()
	h.Write([]byte(bsd))
	return fmt.Sprintf("D27A%08X-0000-4000-8000-000000000001", h.Sum32()%0xFFFFFFFF)
}

func cameraServices(id *ids) []*regNode {
	return []*regNode{
		service("iDroidPreviewScaler", "AppleM2ScalerCSCDriver", base, vDict{
			{"IOSurfaceAcceleratorCapabilitiesDict", vDict{
				{"IOSurfaceAcceleratorFilterHorizontalTapsCount", vNum(2)},
				{"IOSurfaceAcceleratorFilterVerticalTapsCount", vNum(2)},
				{"IOSurfaceAcceleratorFilterHorizontalPhasesCount", vNum(256)},
				{"IOSurfaceAcceleratorFilterVerticalPhasesCount", vNum(256)},
				{"IOSurfaceAcceleratorFilterCoefficientsPrePointBits", vNum(2)},
				{"IOSurfaceAcceleratorFilterCoefficientsPostPointBits", vNum(8)},
				{"IOSurfaceAcceleratorCapabilitiesSymmetricScaling", vBool(false)},
				{"IOSurfaceAcceleratorCapabilitiesMaxHUpscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMaxVUpscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMaxHDownscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMaxVDownscale", vNum(4)},
				{"IOSurfaceAcceleratorCapabilitiesMinSourceWidth", vNum(2)},
				{"IOSurfaceAcceleratorCapabilitiesMinSourceHeight", vNum(2)},
				{"IOSurfaceAcceleratorCapabilitiesMinDestWidth", vNum(2)},
				{"IOSurfaceAcceleratorCapabilitiesMinDestHeight", vNum(2)},
			}},
		}, id),
		service("iDroidCamera", "AppleCamera", base, vDict{{"FirmwareLoaded", vBool(true)}}, id),
	}
}

func buildRegistry(dt *dtNode, camera bool) *regNode {
	id := &ids{0x100000100}
	deviceFills, deviceAdded = nil, phoneAdded
	m, _ := dt.prop("model")
	watch := strings.HasPrefix(cstr(m), "Watch")
	if watch {
		deviceFills, deviceAdded = watchFills, watchAdded
	}
	pad := strings.HasPrefix(cstr(m), "iPad")
	if pad {
		deviceFills, deviceAdded = padFills, padAdded()
		if f, ok := padFillsByModel[cstr(m)]; ok {
			deviceFills = f
		}
	}
	vision := strings.HasPrefix(cstr(m), "RealityDevice")
	if vision {
		deviceFills, deviceAdded = visionFills, visionAdded()
	}
	tv := strings.HasPrefix(cstr(m), "AppleTV")
	if tv {
		deviceFills, deviceAdded = tvFills, tvAdded()
	}
	home := isHomeModel(cstr(m))
	if home {
		deviceFills, deviceAdded = homeFills, tvAdded()
	}
	if numbers := tableNumbers(dt, cstr(m)); numbers != nil && !watch {
		// The chip and board numbers are the table's where the tree has plain zeroes
		// (devices.json: T8160 and T8132, and the board of each model). Preserve other
		// node overrides in deviceAdded (such as visionOS's product/product-id).
		next := make(map[string][]kv, len(deviceAdded)+1)
		for k, v := range deviceAdded {
			next[k] = append([]kv{}, v...)
		}
		next["chosen"] = append(next["chosen"], numbers...)
		deviceAdded = next
	}
	tree := dtToNodes(dt, id)
	// Only services the kernel implements (or that are harmless when present) are published:
	// a published service sends its clients down the hardware path.
	services := []*regNode{
		service("IOResources", "IOResources", base, vDict{{"IOKit", vBool(true)}, {"IOBSD", vBool(true)},
			{"IOConsoleUsers", vBool(true)}}, id),
		service("AppleMobileFileIntegrity", "AppleMobileFileIntegrity", base, nil, id),
		service("IOPMrootDomain", "IOPMrootDomain", base,
			vDict{{"SleepSupported", vBool(false)}, {"System Capabilities", vNum(0x1f)}}, id),
		service("IOCoreSurfaceRoot", "IOSurfaceRoot", base, nil, id), // IOSurface matches it by this name
		service("AppleSEPManager", "AppleSEPManager", base, nil, id),
		service("AppleKeyStore", "AppleKeyStore", base, nil, id),
	}
	if camera {
		services = append(services, cameraServices(id)...)
	}
	services = append(services,
		service("IOKitDiagnostics", "IOKitDiagnostics", base, nil, id),
		service("IOUserServer", "IOUserServer", base, nil, id),
	)
	// Storage: the NVMe-backed APFS container and its volumes, as the boot sees them.
	media := []string{"IOMedia", "IOStorage", "IOService", "IORegistryEntry", "OSObject"}
	const apfsContent = "41504653-0000-11AA-AA11-00306543ECAC"
	roleValues := map[string]uint64{"System": 0x1, "User": 0x2, "Recovery": 0x4, "VM": 0x8, "Preboot": 0x10,
		"Installer": 0x20, "Data": 0x40, "Baseband": 0x80, "Update": 0xC0, "xART": 0x100, "Hardware": 0x140}
	volume := func(bsd, role, name string, writable, sealed bool, snapshot string) *regNode {
		parts := strings.Split(bsd, "s")
		minor, _ := strconv.Atoi(parts[len(parts)-1])
		sealedStr := "No"
		if sealed {
			sealedStr = "Yes"
		}
		props := vDict{{"BSD Name", vStr(bsd)}, {"RoleValue", vNum(roleValues[role])}, {"BSD Major", vNum(1)},
			{"BSD Minor", vNum(uint64(minor + 3))}, {"Role", strs(role)}, {"FullName", vStr(name)},
			{"UUID", vStr(volumeUUID(bsd))}, {"Content", vStr(apfsContent)}, {"Writable", vBool(writable)},
			{"Sealed", vStr(sealedStr)}, {"Whole", vBool(false)}, {"Leaf", vBool(true)}, {"Removable", vBool(false)},
			{"Ejectable", vBool(false)}, {"Encrypted", vBool(!sealed)}, {"Size", vNum(4 << 30)},
			{"Preferred Block Size", vNum(4096)}, {"Open", vBool(true)}, {"Status", vStr("Online")}}
		var kids []*regNode
		if snapshot != "" {
			kids = append(kids, &regNode{name: snapshot, class: "AppleAPFSSnapshot", chain: cat(media, "AppleAPFSSnapshot"),
				planes: 1, id: id.take(), props: vDict{{"BSD Name", vStr(bsd + "s1")}, {"Role", strs(role)},
					{"Content", vStr(apfsContent)}, {"Writable", vBool(false)}}})
		}
		return &regNode{name: name, class: "AppleAPFSVolume", chain: cat(media, "AppleAPFSVolume"), planes: 1,
			id: id.take(), props: props, children: kids}
	}
	container := &regNode{name: "AppleAPFSContainer", class: "AppleAPFSContainer",
		chain:  []string{"AppleAPFSContainer", "IOStorage", "IOService", "IORegistryEntry", "OSObject"},
		planes: 1, id: id.take(),
		props: vDict{{"BSD Name", vStr("disk0s1")}, {"Content", vStr("EF57347C-0000-11AA-AA11-00306543ECAC")},
			{"UUID", vStr("D27A0000-0000-4000-8000-0000000000C0")}}}
	container.children = []*regNode{
		volume("disk0s1s1", "System", "System", false, true, "com.apple.os.update-0000000000000000"),
		volume("disk0s1s2", "Data", "Data", true, false, ""),
		volume("disk0s1s3", "Preboot", "Preboot", true, false, ""),
		volume("disk0s1s4", "VM", "VM", true, false, ""),
		volume("disk0s1s5", "Update", "Update", true, false, ""),
		volume("disk0s1s6", "xART", "xART", true, false, ""),
		volume("disk0s1s7", "Hardware", "Hardware", true, false, ""),
	}
	if home {
		// Its usermanagerd keeps the local user in a volume of its own, which it has newfs_apfs
		// make at the first boot: that looks for the container's scheme and media, and finds the
		// new volume by the index it is answered (7, kernel/iokit.cpp). Without the volume the user
		// is thrown away again, and BreadBoard ends as it looks its user up.
		container.chain = cat(container.chain[1:], "AppleAPFSContainer", "AppleAPFSContainerScheme", "IOPartitionScheme")
		container.children = append(container.children, volume("disk0s1s8", "User", "User", true, false, ""))
	}
	physical := &regNode{name: "APPLE SSD", class: "IOMedia", chain: media, planes: 1, id: id.take(),
		props: vDict{{"BSD Name", vStr("disk0")}, {"Whole", vBool(true)}, {"Size", vNum(128 << 30)},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(0)}, {"Preferred Block Size", vNum(4096)},
			{"Content", vStr("GUID_partition_scheme")}}}
	physical.children = []*regNode{{name: "Container", class: "IOMedia", chain: media, planes: 1, id: id.take(),
		props: vDict{{"BSD Name", vStr("disk0s1")}, {"Content", vStr(strings.Replace(apfsContent, "41504653", "7C3457EF", 1))},
			{"BSD Major", vNum(1)}, {"BSD Minor", vNum(1)}, {"Preferred Block Size", vNum(4096)},
			{"Whole", vBool(false)}, {"Size", vNum(128 << 30)}},
		children: []*regNode{container}}}
	if home {
		physical.children[0].chain = cat(media, "AppleAPFSMedia")
	}
	services = append(services, physical)

	// Input. Touch: the panel's sensor as a generic HID digitizer (an IOHIDEventService the
	// HID event system in backboardd opens through IOHIDEventServicePlugin). On the phone
	// the sensor is AppleMultitouchSPI, whose frames a user-space plug-in turns into events
	// with firmware and calibration that are not here; a touch screen that reports
	// finished digitizer events is what the host's touches amount to. Buttons: the side
	// and volume buttons, keys of the consumer page.
	// On visionOS (RealityDevice), native input uses a pointer (0x01/0x02) and keyboard
	// (0x01/0x06) rather than a 2D touchscreen digitizer.
	var touch *regNode
	if vision {
		services = append(services,
			hidService(id, "keyboard", "Apple Internal Keyboard", 0x01, 0x06, vDict{
				{"Built-In", vBool(false)},
				{"Transport", vStr("USB")},
			}),
			hidService(id, "pointer", "Mouse", 0x01, 0x02, vDict{
				{"Built-In", vBool(false)},
				{"Transport", vStr("USB")},
				{"HIDPointerAcceleration", vNum(0x10000)},
			}),
			hidService(id, "buttons", "Buttons", 0x0C, 0x01, nil),
			// The Digital Crown: SurfBoard takes its turns from the built-in service of this pair.
			hidService(id, "crown", "Digital Crown", 0xFF0B, 0x01, nil),
		)
	} else if tv {
		// tvOS: a hardware keyboard's arrows, Return and Escape move its focus, select and go
		// back, as the Siri Remote's clickpad and Back button do; the remote's other buttons
		// (Home, Play/Pause) are keys of the consumer page.
		services = append(services,
			hidService(id, "keyboard", "Apple Internal Keyboard", 0x01, 0x06, vDict{
				{"Built-In", vBool(false)},
				{"Transport", vStr("USB")},
			}),
			hidService(id, "buttons", "Buttons", 0x0C, 0x01, nil),
		)
	} else {
		touch = hidService(id, "touchscreen", "Touchscreen", 0x0D, 0x04, vDict{{"DisplayIntegrated", vBool(true)}})
		services = append(services, touch)
		// An iPhone Duo's second panel has its own touch sensor (the device tree's multi-touch2),
		// which backboardd ties to that panel's display by the display's identity (displayUUID,
		// its framebuffer's IOMFBUUID): its touches land on the inner panel's scenes.
		if cstr(m) == duoDevice {
			services = append(services, hidService(id, "touchscreen2", "Touchscreen", 0x0D, 0x04, vDict{
				{"DisplayIntegrated", vBool(true)}, {"displayUUID", vStr(displayUUID(dt, 1))}}))
		}
		services = append(services, hidService(id, "buttons", "Buttons", 0x0C, 0x01, nil))
	}
	// The motion sensors: the phone's (a watch's are not fed by anything yet).
	if !watch && !tv && !home {
		motion := motionServices(id)
		if cstr(m) == duoDevice {
			for _, s := range motion {
				if s.name == "accel" || s.name == "gyro" {
					s.props.set("LocationID", vNum(duoIMULocation))
				}
			}
		}
		services = append(services, motion...)
		if cstr(m) == duoDevice {
			services = append(services, hingeServices(id)...)
		}
		if !pad && !vision {
			services = append(services, ringerService(id))
		}
	}

	services = append(services, batteryService(id))

	var find func(n *regNode, name string) *regNode
	find = func(n *regNode, name string) *regNode {
		if n.name == name {
			return n
		}
		for _, c := range n.children {
			if r := find(c, name); r != nil {
				return r
			}
		}
		return nil
	}
	// One Data volume holds everything here: without the separate User volume (and the
	// sessions restore binds to it) the tree must not announce the split layout, or
	// usermanagerd refuses to boot with no user sessions.
	if fs := find(tree, "filesystems"); fs != nil {
		fs.props.del("e-apfs")
	}
	var drop func(n *regNode, name string)
	drop = func(n *regNode, name string) {
		kept := n.children[:0]
		for _, c := range n.children {
			if c.name != name {
				kept = append(kept, c)
			}
		}
		n.children = kept
		for _, c := range n.children {
			drop(c, name)
		}
	}
	// The tree's Wi-Fi chip is not there. The kernel adds a node of its own for the Wi-Fi it does
	// have (kernel/iokit.cpp, --wifi); launchd loads wifid for it. With this node and no driver
	// behind it wifid would never get as far as serving its clients, and they wait for it forever.
	drop(tree, "wlan")
	// No modem either: without the baseband node launchd loads CommCenter's non-cellular
	// job and the telephony stack answers as on a Wi-Fi-only device, instead of waiting
	// for a baseband that never boots.
	drop(tree, "baseband")
	// No DisplayPort pipes (dispext0, and dispext1 on an iPad Air), which every model with
	// USB-C has: nothing is plugged in, and no framebuffer is there for them. IOMobileFramebuffer.framework counts arm-io's display
	// pipes and waits, in each process that asks for the main display, until as many
	// framebuffers are published or a timeout passes: 30 seconds, in backboardd at each start.
	// Nor on an Apple TV, whose television is the display synthesized below as disp0, the one
	// framebuffer.
	drop(tree, "dispext0")
	drop(tree, "dispext1")
	// An iPhone Duo's second panel (dispsec), which the kernel tells apart by name. The
	// framework names a built-in display by its service's "primary": none or 0, "primary";
	// N, "primary-N". A display not the main one needs an identity of its own: FrontBoard
	// stops SpringBoard on one without, and Core Animation takes it from the framebuffer's
	// IOMFBUUID (displayUUID).
	if sec := find(tree, "dispsec"); sec != nil && cstr(m) == duoDevice {
		sec.children = append(sec.children, &regNode{name: "dispsec", class: "IOMobileFramebufferShim",
			chain: append([]string{"IOMobileFramebufferShim", "IOMobileFramebuffer"}, base...), planes: 1, id: id.take(),
			props: vDict{{"IOClass", vStr("IOMobileFramebufferShim")}, {"IOProviderClass", vStr("AppleARMIODevice")},
				{"IOUserClientClass", vStr("IOMobileFramebufferUserClient")}, {"IOMFBDisplayExternal", vBool(false)},
				{"primary", vU32(1)}, {"IOMFBUUID", vStr(displayUUID(dt, 1))}}})
	}
	// Display: the framebuffer service sits on the DeviceTree's display pipe (disp0), where
	// IOMobileFramebuffer.framework looks for device_type and the panel properties.
	// RealityDevice14,1 (N301AP) has no physical disp0 pipe in its DeviceTree (displays go
	// through R1), so synthesize disp0 under arm-io for wakeboardd's V201 IOMobileFramebuffer path.
	// An Apple TV (J255AP) has only the television's pipe (dispext0): it gets the same.
	disp0 := find(tree, "disp0")
	if disp0 == nil && (vision || tv) {
		if armIO := find(tree, "arm-io"); armIO != nil {
			disp0 = &regNode{
				name:   "disp0",
				class:  "IOService",
				chain:  []string{"IOService", "IORegistryEntry", "OSObject"},
				planes: 2,
				id:     id.take(),
				props: vDict{
					{"name", vData([]byte("disp0\x00"))},
					{"device_type", vData([]byte("display-subsystem\x00"))},
					{"compatible", vData([]byte(map[bool]string{true: "disp0,t8110\x00", false: "disp0,t8112\x00"}[tv]))},
					{"primary", vData(u32(0))},
					{"dot-pitch-float", vData(u32(0x43100000))}, // 144.0f
				},
			}
			armIO.children = append(armIO.children, disp0)
		}
	}
	if disp0 != nil {
		// V68AP has separate sensors for disp0 and dispsec. Only expose the
		// one wired to our framebuffer. The primary ALS identifies its HID
		// LocationID (CoreBrightness CBALSNode and CBDigitizerNode).
		if touch != nil && find(tree, "multi-touch2") != nil {
			bindMainTouch(touch, disp0, find(tree, "multi-touch"), find(tree, "als"))
		}
		fb := &regNode{name: "disp0", class: "IOMobileFramebufferShim",
			chain: append([]string{"IOMobileFramebufferShim", "IOMobileFramebuffer"}, base...), planes: 1, id: id.take(),
			props: vDict{{"IOClass", vStr("IOMobileFramebufferShim")}, {"IOProviderClass", vStr("AppleARMIODevice")},
				{"IOUserClientClass", vStr("IOMobileFramebufferUserClient")}, {"IOMFBDisplayExternal", vBool(false)}}}
		if pad || vision || tv {
			// One surface per swap. Keep full-screen Metal layers in the composite
			// instead of letting MapKit take a separate plane (tiann/iDroid 94aaccb).
			fb.props.set("IOMFBNumLayers", vDict{{"MaxNumLayers", vU32(1)}, {"FullFrameRequired", vBool(true)}})
		}
		if vision || tv {
			// The virtual display's one timing is the model's panel (devices.json), the size
			// visionOS draws its view of the room at, and an Apple TV's television.
			w, h := 1280, 720
			if p, ok := panelFor(cstr(m)); ok {
				w, h = p[0], p[1]
			}
			fb.props.set("IOFBTransform", vU32(0))
			fb.props.set("IOMFBUUID", vStr(displayUUID(dt, 0)))
			fb.props.set("IOMFBDisplayRefresh", vU32(60))
			fb.props.set("DisplayAttributes", vDict{
				{"ProductAttributes", vDict{
					{"ManufacturerID", vStr("APP")},
					{"LegacyManufacturerID", vU32(0x0610)},
					{"ProductID", vU32(0xA050)},
					{"ProductName", vStr("Virtual Display")},
					{"SerialNumber", vU32(0)},
					{"YearOfManufacture", vU32(2026)},
					{"WeekOfManufacture", vU32(1)},
					{"MaxHorizontalImageSize", vU32(23)},
					{"MaxVerticalImageSize", vU32(13)},
				}},
				{"DefaultColorSpaceIsSRGB", vBool(true)},
			})
			fb.props.set("ColorElements", vArray{
				vDict{
					{"ID", vU32(1)}, {"PixelEncoding", vU32(0)}, {"Depth", vU32(8)},
					{"Colorimetry", vU32(1)}, {"EOTF", vU32(0)}, {"DynamicRange", vU32(0)},
					{"Range", vU32(0)}, {"Score", vU32(1)},
				},
			})
			fb.props.set("TimingElements", vArray{
				vDict{
					{"ID", vU32(1)}, {"IsPreferred", vBool(true)}, {"IsVirtual", vBool(false)}, {"Score", vU32(1)},
					{"HorizontalAttributes", vDict{
						{"Active", vU32(uint32(w))}, {"Total", vU32(uint32(w + 80))},
						{"PreciseSyncRate", vU32(60 << 16)}, {"SyncRate", vU32(60 << 16)},
					}},
					{"VerticalAttributes", vDict{
						{"Active", vU32(uint32(h))}, {"Total", vU32(uint32(h + 60))},
						{"PreciseSyncRate", vU32(60 << 16)}, {"SyncRate", vU32(60 << 16)},
					}},
					{"ColorModes", vArray{vU32(1)}},
				},
			})
		}
		disp0.children = append(disp0.children, fb)
	}
	if node := find(tree, "backlight"); node != nil && lcd(dt) {
		node.children = append(node.children, backlightService(node, id))
	}
	// The platform expert is named after the board and carries the device tree root's model
	// and compatible; a tree without them is taken for the phone's.
	model, compatible, board := []byte("iPhone14,7\x00"), []byte("D27AP\x00iPhone14,7\x00AppleARM\x00"), "D27AP"
	if m, ok := dt.prop("model"); ok && len(m) > 1 {
		model = m
	}
	if c, ok := dt.prop("compatible"); ok && len(c) > 1 {
		compatible, board = c, cstr(c)
	}
	serial := "F2LXJ0NN0D27"
	if unitID != "" {
		f, ok := deviceFills["serial-number"]
		if !ok {
			f = fills["serial-number"]
		}
		serial = cstr(unitFill("serial-number", f))
	}
	platform := &regNode{name: board, class: "AppleARMPE",
		chain: []string{"AppleARMPE", "IOPlatformExpert", "IOService", "IORegistryEntry", "OSObject"}, planes: 1, id: id.take(),
		props: vDict{{"IOPlatformSerialNumber", vStr(serial)},
			{"IOPlatformUUID", vStr(unitUUID("6B0E3C9A-1D27-4F2A-9C11-D27A00000001"))},
			{"model", vData(model)}, {"compatible", vData(compatible)},
			{"IOPolledInterface", vStr("")}},
		children: services}
	if watch || unitID != "" || unitECID != 0 {
		// MobileGestalt reads the serial number off the IOPlatformExpertDevice.
		platform.chain = cat(platform.chain[1:], "AppleARMPE", "IOPlatformExpertDevice")
	}
	if strings.HasPrefix(cstr(model), "iPhone") {
		// The platform service and the device tree are siblings in this registry.
		// Readers starting at IOPlatformExpertDevice need the same chip data as
		// MobileGestalt gets from /chosen, including after a device is copied.
		for _, chosen := range tree.children {
			if chosen.name != "chosen" {
				continue
			}
			if unitECID != 0 {
				chosen.props.set("unique-chip-id", vData(u64(unitECID)))
			}
			for _, key := range []string{"chip-id", "unique-chip-id", "board-id"} {
				if v, i := chosen.props.get(key); i >= 0 {
					platform.props.set(key, v)
				}
			}
			break
		}
	}
	if watch {
		// And the chip's name (HardwarePlatform), which Podcasts on a watch takes for granted: it
		// stops itself without one.
		platform.props.set("platform-name", vData([]byte(watchPlatform)))
	}
	return &regNode{name: "Root", class: "IORegistryEntry", chain: []string{"IORegistryEntry", "OSObject"}, planes: 3,
		id: 0x100000100 - 1, props: vDict{{"IOKitBuildVersion", vStr("Darwin Kernel Version 27.2.0")},
			{"OSKernelCPUType", vU32(0x0100000C)}, {"OSKernelCPUSubtype", vU32(2)},
			{"IORegistryPlanes", vDict{{"IOService", vStr("IOService")}, {"IODeviceTree", vStr("IODeviceTree")}}}},
		children: []*regNode{platform, tree}}
}

// powerd matches this IOPMPowerSource. The kernel overlays one host reading per
// request. Capacities are in mAh, except CurrentCapacity and MaxCapacity (percent).
// lcd says whether the tree's panel is lit from behind (an iPad mini's), not one whose
// pixels light themselves (the phone's, the watch's): its backlight node has the table of
// the backlight's current, which only such a panel has.
func lcd(dt *dtNode) bool {
	for _, c := range dt.children {
		if n, _ := c.prop("name"); cstr(n) == "backlight" {
			_, ok := c.prop("milliAmps2DACTablePart1")
			return ok
		}
	}
	return false
}

// The backlight's driver, which an LCD has (AppleARMBacklight), the child of the tree's
// backlight node as the framebuffer is of disp0. BrightnessControl and CoreBrightness, in
// backboardd, make the display's brightness modules only with it, and libEDR's server with
// them, which Core Animation asks at every change of the display's state and waits for
// where nobody serves it; SpringBoard's watchdog on the backlight ends it meanwhile. The
// driver says the range of its brightness and its panel's calibration, which a real one
// reads from the panel; here it is the product's own range, which the tree has (16.16
// fixed-point nits). The brightness set goes nowhere: the host's screen has its own.
func backlightService(node *regNode, id *ids) *regNode {
	fixed := func(name string) uint64 {
		if v, _ := node.props.get(name); v != nil {
			if d, ok := v.(vData); ok && len(d) == 4 {
				return uint64(binary.LittleEndian.Uint32(d))
			}
		}
		return 0
	}
	most, mid, least := fixed("LmaxProduct"), fixed("LmidProduct"), fixed("LminProduct")
	level := func(min, max, v uint64) vDict {
		return vDict{{"min", vNum(min)}, {"max", vNum(max)}, {"value", vNum(v)}}
	}
	milli := func(f uint64) uint64 { return f * 1000 >> 16 }
	return service("AppleARMBacklight", "AppleARMBacklight", base, vDict{
		{"IOProviderClass", vStr("AppleARMIODevice")}, {"backlight-control", vBool(true)},
		{"IODisplayParameters", vDict{{"brightness", level(0, 0x10000, 0x8000)},
			{"BrightnessMilliNits", level(milli(least), milli(most), milli(mid))},
			{"BrightnessMicroAmps", level(0, milli(fixed("calibratedMaxCurrent")), milli(fixed("calibratedMidCurrent")))}}},
		{"backlight-calibration-parameters", vDict{{"lMaxProduct", vNum(most)}, {"lMidProduct", vNum(mid)},
			{"lMinProduct", vNum(least)}, {"lMaxPanel", vNum(most)}, {"lMidPanel", vNum(mid)},
			{"lMinPanel", vNum(least)}, {"milliAmps2NitsScaleFactor", vNum(1 << 16)}}}}, id)
}

func batteryService(id *ids) *regNode {
	return service("AppleSmartBattery", "AppleSmartBattery", cat(base, "IOPMPowerSource"),
		vDict{{"IOUserClientClass", vStr("AppleSmartBatteryManagerUserClient")},
			{"BatteryInstalled", vBool(false)}, {"ExternalConnected", vBool(false)},
			{"AppleRawExternalConnected", vBool(false)}, {"ExternalChargeCapable", vBool(false)},
			{"IsCharging", vBool(false)}, {"FullyCharged", vBool(false)}, {"AtCriticalLevel", vBool(false)},
			{"CurrentCapacity", vNum(0)}, {"MaxCapacity", vNum(100)},
			{"AppleRawCurrentCapacity", vNum(0)}, {"AppleRawMaxCapacity", vNum(3279)},
			{"NominalChargeCapacity", vNum(3279)}, {"DesignCapacity", vNum(3279)},
			{"Voltage", vNum(0)}, {"Amperage", vNum(0)}, {"InstantAmperage", vNum(0)},
			{"Temperature", vNum(0)}, {"CycleCount", vNum(0)},
			{"BatteryData", vDict{{"DesignCapacity", vNum(3279)}, {"NominalChargeCapacity", vNum(3279)},
				{"FullAvailableCapacity", vNum(3279)}, {"AppleRawMaxCapacity", vNum(3279)},
				{"AppleRawCurrentCapacity", vNum(0)}, {"StateOfCharge", vNum(0)},
				{"Voltage", vNum(0)}, {"CycleCount", vNum(0)}}},
			// Stable synthetic serial: Android's gauge does not report a battery serial.
			{"Serial", vStr("IDROIDBATTERY001")}}, id)
}

// displayUUID is the identity of built-in display i past the main one (its framebuffer's
// IOMFBUUID): the device tree's displayN framebuffer-identifier, as on the device, where the
// system finds the panel's own properties by it (MobileGestalt's display list). Our own UUID
// where the tree has none. (From tiann/iDroid#2456, by tiiime.)
func displayUUID(dt *dtNode, i int) string {
	if n := dtNamed(dt, fmt.Sprintf("display%d", i)); n != nil {
		if v, ok := n.prop("framebuffer-identifier"); ok && cstr(v) != "" {
			return cstr(v)
		}
	}
	return fmt.Sprintf("69447269-6F69-4400-8000-%012X", i)
}

// dtNamed is the first node of the device tree with the name, depth first.
func dtNamed(n *dtNode, name string) *dtNode {
	if v, ok := n.prop("name"); ok && cstr(v) == name {
		return n
	}
	for _, c := range n.children {
		if r := dtNamed(c, name); r != nil {
			return r
		}
	}
	return nil
}

func bindMainTouch(touch, display, sensor, als *regNode) {
	if sensor == nil {
		return
	}
	data := func(n *regNode, key string) vData {
		v, _ := n.props.get(key)
		b, _ := v.(vData)
		return b
	}
	link := data(sensor, "service-display")
	if len(link) != 4 || le.Uint32(link) == 0 || !bytes.Equal(link, data(display, "AAPL,phandle")) {
		return
	}
	// BKIOHIDService reads displayUUID. BKHIDDirectTouchEventProcessor
	// maps BKSDisplayUUIDMainKey to BKSHIDEventDisplay.builtinDisplay.
	touch.props.set("displayUUID", vStr("<main>"))
	if als != nil {
		if loc := data(als, "digitizer-location-id"); len(loc) == 4 {
			touch.props.set("LocationID", vNum(le.Uint32(loc)))
		}
	}
}

// ---- OSSerializeBinary ----

const (
	sDict, sArray, sNumber, sSymbol, sString, sData, sBool = 0x01000000, 0x02000000, 0x04000000, 0x08000000, 0x09000000, 0x0A000000, 0x0B000000
	sEnd                                                   = 0x80000000
)

type ser struct{ out []byte }

func (s *ser) word(w uint32) { s.out = le.AppendUint32(s.out, w) }
func hidService(id *ids, name, product string, page, usage uint64, extra vDict) *regNode {
	props := vDict{{"IOClass", vStr("IOHIDEventDriver")}, {"IOProviderClass", vStr("IOHIDInterface")},
		{"IOUserClientClass", vStr("IOHIDEventServiceUserClient")},
		{"HIDServiceSupport", vBool(true)}, {"Built-In", vBool(true)},
		{"Transport", vStr("SPI")}, {"Product", vStr(product)}, {"Manufacturer", vStr("Apple Inc.")},
		{"VendorID", vNum(0x05AC)}, {"ProductID", vNum(0)}, {"LocationID", vNum(0)},
		{"PrimaryUsagePage", vNum(page)}, {"PrimaryUsage", vNum(usage)},
		{"DeviceUsagePairs", vArray{vDict{{"DeviceUsagePage", vNum(page)}, {"DeviceUsage", vNum(usage)}}}},
		{"ReportInterval", vNum(8333)}}
	for _, e := range extra {
		props.set(e.k, e.v)
	}
	return &regNode{name: name, class: "IOHIDEventDriver", chain: cat(base, "IOHIDEventDriver", "IOHIDEventService"),
		planes: 1, id: id.take(), props: props}
}

// Motion: the AOP's sensors with the usage pairs the DeviceTree gives them (device-usage-page,
// device-usage of aop/iop-aop-nub/accel, gyro, compass), and what the AOP works out from them
// itself, as locationd looks it up: device motion on Apple's motion page (whose latest sample
// locationd reads through IOHIDLib's FastPath) and the sensor page's device orientation. All
// fed by the host's sensors.
func motionServices(id *ids) []*regNode {
	return []*regNode{hidService(id, "accel", "Accelerometer", 0xFF00, 0x03, nil),
		hidService(id, "gyro", "Gyro", 0xFF00, 0x09, nil),
		hidService(id, "compass", "Compass", 0xFF00, 0x0A, nil),
		hidService(id, "devicemotion", "Device Motion", 0xFF0C, 0x05, vDict{
			{"IOCFPlugInTypes", vDict{{"0B842ADD-C395-4352-95F6-6585EB515623", vStr("IOHIDFamily.kext/PlugIns/IOHIDLib.plugin")}}}}),
		hidService(id, "northmotion", "North Device Motion", 0xFF0C, 0x04, nil),
		hidService(id, "compassheading", "Compass Heading", 0xFF0C, 0x08, nil),
		hidService(id, "orientation", "Device Orientation", 0x20, 0x8A, nil)}
}

// An iPhone Duo has an accelerometer and a gyro in each half (the device tree's accel and
// accel_1, gyro and gyro_1, with the same usages). CoreMotion tells them apart by LocationID and
// reads the ones at this place, which it writes to its log ("matching properties with
// IMULocationID"); without it an app gets no samples. One pair is enough: nothing asked for the other.
const duoIMULocation = 0x69304D52

// An iPhone Duo's hinge (ported from tiann/iDroid#2456, by tiiime): the angle service, the
// sensor page's hinge angle (0xE4), whose hinge angle events CoreMotion's angle notifier (in
// SpringBoard) copies and is sent, opened by IOHIDLib's plug-in as device motion's is; and
// what the coprocessor works out of it and gravity, the device state (the motion page's
// 0x1D), from which SpringBoard's pose, and with it the panel in use, comes. The kernel has
// the hinge shut until the host says otherwise.
func hingeServices(id *ids) []*regNode {
	return []*regNode{
		hidService(id, "angle", "Angle", 0x20, 0xE4, vDict{
			{"IOCFPlugInTypes", vDict{{"0B842ADD-C395-4352-95F6-6585EB515623", vStr("IOHIDFamily.kext/PlugIns/IOHIDLib.plugin")}}}}),
		hidService(id, "devicestate", "Device State", 0xFF0C, 0x1D, nil)}
}

// The ring/silent switch: a telephony device whose Ringer key (0x2E) is down at ring. At start
// backboardd asks the built-in telephony device for the key, and without one it takes the
// switch for at silent: the ringer's HUD showed silent mode, on every boot. The kernel
// answers with the host's ringer mode.
func ringerService(id *ids) *regNode {
	return hidService(id, "ringer", "Ringer", 0x0B, 0x01, nil)
}

func (s *ser) bytes(b []byte) {
	s.out = append(s.out, b...)
	for len(s.out)%4 != 0 {
		s.out = append(s.out, 0)
	}
}

func (s *ser) value(v value, last bool) {
	e := uint32(0)
	if last {
		e = sEnd
	}
	switch x := v.(type) {
	case vStr: // OSString: length without the NUL
		s.word(sString | e | uint32(len(x)))
		s.bytes([]byte(x))
	case vData:
		s.word(sData | e | uint32(len(x)))
		s.bytes(x)
	case vNum:
		s.word(sNumber | e | 64)
		s.out = le.AppendUint64(s.out, uint64(x))
	case vU32:
		s.word(sNumber | e | 32)
		s.out = le.AppendUint64(s.out, uint64(x))
	case vBool:
		b := uint32(0)
		if x {
			b = 1
		}
		s.word(sBool | e | b)
	case vDict:
		s.word(sDict | e | uint32(len(x)))
		for i, item := range x {
			kb := append([]byte(item.k), 0)
			s.word(sSymbol | uint32(len(kb)))
			s.bytes(kb)
			s.value(item.v, i == len(x)-1)
		}
	case vArray:
		s.word(sArray | e | uint32(len(x)))
		for i, item := range x {
			s.value(item, i == len(x)-1)
		}
	default:
		panic(fmt.Sprintf("registry: no serialization for %T", v))
	}
}

func nodeValue(n *regNode) value {
	var children vArray
	for _, c := range n.children {
		children = append(children, nodeValue(c))
	}
	if children == nil {
		children = vArray{}
	}
	return vDict{{"name", vStr(n.name)}, {"class", vStr(n.class)}, {"chain", strs(n.chain...)},
		{"id", vNum(n.id)}, {"planes", vNum(n.planes)}, {"props", n.props}, {"children", children}}
}

func serializeRegistry(root value) []byte {
	s := &ser{out: []byte{0xd3, 0, 0, 0}}
	s.value(root, true)
	return s.out
}

func readDeviceTree(path string) (*dtNode, []byte, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, nil, err
	}
	b := raw
	if len(b) > 0 && b[0] == 0x30 {
		if b, err = im4pPayload(b); err != nil {
			return nil, nil, err
		}
	}
	dt, err := parseDT(b)
	return dt, raw, err
}

// makeRegistry turns the device's DeviceTree (an IM4P, or its payload) into registry.bin.
func makeRegistry(devicetree, out string, camera bool) error {
	dt, _, err := readDeviceTree(devicetree)
	if err != nil {
		return err
	}
	var reg *regNode
	if isMacTree(dt) {
		reg = buildMacRegistry(dt)
	} else {
		reg = buildRegistry(dt, camera)
	}
	return os.WriteFile(out, serializeRegistry(nodeValue(reg)), 0o644)
}

// Bump whenever what buildRegistry makes changes: a root made before is made again at its
// next boot (refreshRegistry).
const registryVersion = "9\n"

// The same for the x1 generation's trees (the iPhone Duo's, which was the first: its roots
// carry this stamp, and the phones of its year).
const x1RegistryVersion = "duo-6\n"

// The same for what buildRegistry makes of a watch's tree alone, so that a change there makes
// the watches' registries again and leaves the phones' (which keep no tree to make one from
// where an older fwprep installed them).
const watchRegistryVersion = "3.3\n"

// The same for macOS roots.
const macRegistryVersion = "mac-3\n"

// And of an iPad's tree.
const padRegistryVersion = "3\n"

// And of an Apple Vision Pro's tree.
const visionRegistryVersion = "vision-4\n"

// And of an Apple TV's tree.
const tvRegistryVersion = "tv-1\n"

// And of a HomeView's tree.
const homeRegistryVersion = "home-1\n"

// stampFor is the version a registry made from this tree is stamped with.
func stampFor(dt *dtNode) string {
	if m, _ := dt.prop("model"); x1Model(cstr(m)) != nil {
		return x1RegistryVersion
	} else if strings.HasPrefix(cstr(m), "Watch") {
		return watchRegistryVersion
	} else if strings.HasPrefix(cstr(m), "Mac") {
		return macRegistryVersion
	} else if strings.HasPrefix(cstr(m), "iPad") {
		return padRegistryVersion
	} else if strings.HasPrefix(cstr(m), "RealityDevice") {
		return visionRegistryVersion
	} else if strings.HasPrefix(cstr(m), "AppleTV") {
		return tvRegistryVersion
	} else if isHomeModel(cstr(m)) {
		return homeRegistryVersion
	}
	return registryVersion
}

// Where a root keeps its registry, the stamp of the version that made it, and the device
// tree it was made from.
const (
	registryDir   = "System/Library/Caches/idroid"
	registryFile  = "registry.bin"
	registryStamp = "registry.version"
	registryTree  = "DeviceTree"
)

// refreshRegistry makes the root's registry again when an older fwprep made it, or when
// registry.bin is missing or corrupt (e.g. zero-filled after a host crash while its tiny
// stamp survived): from the kept device tree, from a downloaded tree, or by updating the
// battery service in place.
func refreshRegistry(root, tree string) (bool, error) {
	dir := filepath.Join(root, registryDir)
	stamp, err := os.ReadFile(filepath.Join(dir, registryStamp))
	if err != nil && !os.IsNotExist(err) {
		return false, err
	}
	_, regErr := readRegistry(filepath.Join(dir, registryFile))
	regOK := regErr == nil
	dt, _, keptErr := readDeviceTree(filepath.Join(dir, registryTree))
	if keptErr == nil {
		if regOK && string(stamp) == unitStamp(stampFor(dt)) {
			return false, nil
		}
		return true, writeRegistry(dir, dt, nil)
	}
	if unitECID != 0 && tree == "" {
		return false, fmt.Errorf("cannot set a UDID without the retained device tree: %w", keptErr)
	}
	if regOK && err == nil && string(stamp) == registryVersion && unitECID == 0 {
		return false, nil
	}
	if tree != "" {
		return true, installRegistry(root, tree)
	}
	if !os.IsNotExist(keptErr) {
		return false, fmt.Errorf("read retained device tree: %w", keptErr)
	}
	if !regOK {
		return false, fmt.Errorf("registry.bin is missing or invalid (%w) and no device tree is available", regErr)
	}
	switch string(stamp) {
	case "", "1\n", "2\n", "3\n", "4\n", "5\n", "6\n", "7\n", "8\n":
		return true, migrateRegistry(dir)
	default:
		return false, fmt.Errorf("cannot migrate registry version %q without its device tree", stamp)
	}
}

// installRegistry makes the root's registry from the device tree, and keeps the tree and
// the version beside it.
func installRegistry(root, tree string) error {
	dt, raw, err := readDeviceTree(tree)
	if err != nil {
		return err
	}
	dir := filepath.Join(root, registryDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	return writeRegistry(dir, dt, raw)
}

func writeRegistry(dir string, dt *dtNode, keepTree []byte) error {
	if keepTree != nil {
		if err := writeFileAtomic(filepath.Join(dir, registryTree), keepTree); err != nil {
			return err
		}
	}
	sv := installedOS(filepath.Join(dir, "../../../.."))
	if err := writeIdentity(dir, dt, sv); err != nil {
		return err
	}
	var reg *regNode
	if isMacTree(dt) {
		reg = buildMacRegistry(dt)
	} else {
		reg = buildRegistry(dt, false)
		model, _ := dt.prop("model")
		if k, ok := phoneKernels[sv.ProductBuildVersion]; ok && strings.HasPrefix(cstr(model), "iPhone") {
			reg.props.set("IOKitBuildVersion", vStr("Darwin Kernel Version "+k.release))
		}
	}
	return writeRegistryAndStamp(dir, nodeValue(reg), unitStamp(stampFor(dt)))
}

func writeRegistryAndStamp(dir string, v value, stamp string) error {
	if err := writeFileAtomic(filepath.Join(dir, registryFile), serializeRegistry(v)); err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(dir, registryStamp), []byte(stamp))
}

func writeFileAtomic(path string, data []byte) error {
	return writeFileAtomicMode(path, data, 0o644)
}

func writeFileAtomicMode(path string, data []byte, mode os.FileMode) error {
	tmp, err := os.CreateTemp(filepath.Dir(path), filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	if err := tmp.Chmod(mode); err != nil {
		tmp.Close()
		return err
	}
	_, writeErr := tmp.Write(data)
	var syncErr error
	if writeErr == nil {
		// Flush data extents before rename so a sudden host crash or kernel panic
		// cannot leave a renamed multi-MB file (launchd.plist, registry.bin) with
		// zero-filled blocks while its small version stamp survives (#1200, #1026).
		syncErr = tmp.Sync()
	}
	closeErr := tmp.Close()
	if writeErr != nil {
		return writeErr
	}
	if syncErr != nil {
		return syncErr
	}
	if closeErr != nil {
		return closeErr
	}
	return os.Rename(tmp.Name(), path)
}

// What MobileGestalt keeps of its answers on the Data volume. They are worked out once, from
// the registry among other things, and read by every program from then on.
const gestaltCache = "private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"

// dropGestaltCache removes those answers from a root whose registry was made again, so that
// iOS works them out at its next boot against the device as it is now. (An iPhone Duo's
// carried "a virtual machine" from before its hinge had sensors, and CoreMotion opens no
// physical sensor on one.)
func dropGestaltCache(root string) error {
	if err := os.Remove(filepath.Join(root, gestaltCache)); err != nil && !os.IsNotExist(err) {
		return err
	}
	return nil
}

func registryCmd(args []string) error {
	fl := flag.NewFlagSet("registry", flag.ExitOnError)
	root := fl.String("root", "", "the root whose registry to make again if an older fwprep made it")
	camera := fl.Bool("camera", false, "include the experimental D27 camera and preview scaler in an output registry")
	unit := fl.String("unit", "", "what tells this device from others of its model: its serial numbers are made from it")
	ecid := fl.String("ecid", "", "iPhone unique chip ID as 16 hexadecimal digits")
	fl.Parse(args)
	unitID = *unit
	unitECID = 0
	if *ecid != "" {
		n, err := strconv.ParseUint(*ecid, 16, 64)
		if err != nil || len(*ecid) != 16 || n == 0 || n == ^uint64(0) {
			return fmt.Errorf("invalid unique chip ID %q", *ecid)
		}
		unitECID = n
	}
	if *root != "" {
		if *camera || fl.NArg() > 1 {
			usage()
		}
		made, err := refreshRegistry(*root, fl.Arg(0))
		if made {
			fmt.Println("registry: made again")
			if err == nil {
				err = dropGestaltCache(*root)
			}
		}
		return err
	}
	if fl.NArg() != 2 {
		usage()
	}
	return makeRegistry(fl.Arg(0), fl.Arg(1), *camera)
}
