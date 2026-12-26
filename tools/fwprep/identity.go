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

// writeIdentity writes or removes the identity beside the registry in dir, which is
// System/Library/Caches/idroid of a root (or of a directory with nothing else in it).
func writeIdentity(dir string, dt *dtNode) error {
	path := filepath.Join(dir, identityFile)
	m, _ := dt.prop("model")
	model := cstr(m)
	uuid := ""
	if unitID != "" {
		uuid = "uuid=" + strings.ReplaceAll(unitUUID(""), "-", "") // gethostuuid
	}
	// The kernel defaults describe the original phone build only. Keep the
	// installed version for other builds even when the hardware is the same.
	sv := installedOS(filepath.Join(dir, "../../../.."))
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
