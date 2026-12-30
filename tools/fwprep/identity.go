// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/blacktop/go-plist"
)

// The device ikernel answers as (kernel/identity.h), where the root's firmware is not the
// phone's: the device tree's model, board and target type, the system version of the root,
// and the panel. Only the original phone uses ikernel's defaults without this file.
const identityFile = "identity"

const phoneModel = "iPhone14,7"

// The built-in panels of models the table (devices.json) has not, in pixels and pixels an
// inch (Apple's published sizes): trees `fwprep registry` can be given without a firmware
// of theirs to install.
var otherPanels = map[string][3]int{
	"Watch7,3": {352, 430, 326},                              // Series 9, 41 mm
	"Watch7,2": {396, 484, 326}, "Watch7,4": {396, 484, 326}, // Series 9, 45 mm
	"Watch7,5":       {410, 502, 338},   // Ultra 2
	"MacBookAir10,1": {2560, 1600, 227}, // MacBook Air 13" M1
	"iPad14,2":       {1488, 2266, 326}, // iPad mini (6th generation), cellular
}

// panelFor is the model's built-in panel (the iPhone Duo's is its outer display, disp0).
func panelFor(model string) ([3]int, bool) {
	if m := modelsByID[model]; m != nil {
		return [3]int{m.Panel.Width, m.Panel.Height, m.Panel.PPI}, true
	}
	p, ok := otherPanels[model]
	return p, ok
}

// The second built-in panel of a device that has one, at the first one's density: an iPhone
// Duo's inner panel (display1), the framebuffer on the device tree's dispsec. (Apple's
// published size.)
var panels2 = map[string][2]int{duoDevice: {2007, 2853}}

// What the kernel is booted with (kern.bootargs) where the system needs some: an iPhone Duo's
// SpringBoard takes its hinge's pose, and moves to the inner panel as the phone opens, only
// with display-support=3 (SpringBoardFoundation's SBFBootArgs displaySupportEquals3); without
// it, it takes the phone for one without a hinge. (From tiann/iDroid#2456, by tiiime.)
var bootArgs = map[string]string{duoDevice: "display-support=3"}

type systemVersion struct {
	ProductVersion      string
	ProductBuildVersion string
}

// Read the installed root rather than inferring the OS from hardware shared by several releases.
func installedOS(root string) (sv systemVersion) {
	b, err := os.ReadFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"))
	if err == nil {
		if _, err := plist.Unmarshal(b, &sv); err == nil {
			return sv
		}
	}
	return systemVersion{}
}

// Release identifiers reported by the T8110 kernel for each supported older
// phone build. Product versions alone cannot determine XNU's release or revision.
var phoneKernels = map[string]struct{ release, built, xnu string }{
	"23G90":  {"25.6.0", "Thu Jul 30 12:45:21 PDT 2026", "12377.162.14~4"},
	"22G100": {"24.6.0", "Tue Jul 15 21:54:59 PDT 2025", "11417.140.69~16"},
	"21H16":  {"23.6.0", "Thu Aug  1 00:13:42 PDT 2024", "10063.142.1.700.5~1"},
	"20G81":  {"22.6.0", "Wed Jun 28 20:52:14 PDT 2023", "8796.142.1~1"},
	"19G82":  {"21.6.0", "Wed Aug 10 15:38:26 PDT 2022", "8020.142.2~1"},
}

// writeIdentity writes or removes the identity beside the registry in dir, which is
// System/Library/Caches/idroid of a root (or of a directory with nothing else in it).
func writeIdentity(dir string, dt *dtNode, sv systemVersion) error {
	path := filepath.Join(dir, identityFile)
	m, _ := dt.prop("model")
	model := cstr(m)
	uuid := ""
	if unitID != "" {
		uuid = "uuid=" + strings.ReplaceAll(unitUUID(""), "-", "") // gethostuuid
	}
	// The kernel defaults describe the original phone build only. Keep the
	// installed version for other builds even when the hardware is the same.
	if model == "" || (model == phoneModel && (sv.ProductBuildVersion == "" || sv.ProductBuildVersion == "24B156")) {
		if uuid != "" {
			return writeFileAtomic(path, []byte(uuid+"\n"))
		}
		if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
			return err
		}
		return nil
	}
	c, _ := dt.prop("compatible")
	t, _ := dt.prop("target-type")
	lines := []string{"machine=" + model, "board=" + cstr(c), "target_type=" + cstr(t)}
	if strings.HasPrefix(model, "Watch") {
		lines = append(lines, "hostname=Apple-Watch")
	} else if strings.HasPrefix(model, "Mac") {
		lines = append(lines, "hostname=Mac")
	} else if strings.HasPrefix(model, "RealityDevice") {
		lines = append(lines, "hostname=Apple-Vision-Pro")
	} else if strings.HasPrefix(model, "AppleTV") {
		lines = append(lines, "hostname=Apple-TV")
	} else if isHomeModel(model) {
		lines = append(lines, "hostname=HomeView")
	}
	if strings.HasPrefix(model, "iPad") {
		lines = append(lines, "hostname=iPad")
	}
	if sv.ProductVersion != "" && sv.ProductBuildVersion != "" {
		lines = append(lines, "os_version="+sv.ProductVersion, "os_build="+sv.ProductBuildVersion)
	}
	if k, ok := phoneKernels[sv.ProductBuildVersion]; ok && strings.HasPrefix(model, "iPhone") {
		lines = append(lines, "os_release="+k.release,
			fmt.Sprintf("kern_version=Darwin Kernel Version %s: %s; root:xnu-%s/RELEASE_ARM64_T8110", k.release, k.built, k.xnu))
	}
	if p, ok := panelFor(model); ok {
		lines = append(lines, fmt.Sprintf("panel_width=%d", p[0]), fmt.Sprintf("panel_height=%d", p[1]),
			fmt.Sprintf("panel_ppi=%d", p[2]))
	}
	if p, ok := panels2[model]; ok {
		lines = append(lines, fmt.Sprintf("panel2_width=%d", p[0]), fmt.Sprintf("panel2_height=%d", p[1]))
	}
	if v, ok := bootArgs[model]; ok {
		lines = append(lines, "boot_args="+v)
	}
	if uuid != "" {
		lines = append(lines, uuid)
	}
	return writeFileAtomic(path, []byte(strings.Join(lines, "\n")+"\n"))
}
