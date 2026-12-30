// SPDX-License-Identifier: GPL-3.0-or-later

// fwprep jb -roothide: the roothide packages (a package manager and roothide's Procursus bootstrap) in a
// jbroot, the way roothide's Bootstrap app (MIT) lays one out, without its basebin and
// bootstrapd: ikernel injects tweaks itself, into the apps the user picks.
//
// A jbroot is /var/containers/Bundle/Application/.jbroot-<16 hex digits>, the digits a random
// value whose low byte is the XOR of the other seven (libroothide's is_jbrand_value), and a
// second directory, /var/mobile/Containers/Shared/AppGroup/ with the same name, holds its
// var. Every binary finds the jbroot from where it is: each directory with a Mach-O has a
// ".jbroot" link back up to it, which dpkg makes when it installs a package, and fwprep
// makes for the packages it unpacks itself.
//
// rootless (/var/jb) and roothide never share a root: each refuses to install while the other
// is there, and jb -remove takes away either.
package main

import (
	"crypto/rand"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strings"
)

// roothide's Bootstrap at a fixed commit: its Procursus bootstrap for CoreFoundation 1900 (iOS
// 27 has none of its own; 0.4's rootless bootstrap is the 1900 one too).
const rhBootstrapCommit = "053072440b88c9533c43df8cdcceb693d7a78ba4"

var rhInputs = []struct{ name, url, sha256 string }{
	{"roothide-bootstrap-1900.tar.zst",
		"https://raw.githubusercontent.com/roothide/Bootstrap/" + rhBootstrapCommit + "/strapfiles/bootstrap-1900.tar.zst",
		"420f72d1a62c9f884733cdefc596728469482a48858ec7ceca4d3ab2d3cba56c"},
	// Since 0.10 the package manager is Irisin's roothide build (jbInputs says more); before,
	// it was Bootstrap's sileo.deb.
	{"wiki.qaq.irisin_5.2.2_iphoneos-arm64e.deb",
		"https://github.com/Lakr233/Irisin/releases/download/v5.2.2/wiki.qaq.irisin_5.2.2_iphoneos-arm64e.deb",
		"1e4603af785ac960e5e7e0982e13c48b8ce7adfd34097a6d491d1aa3476e5633"},
}

// roothide's Procursus's launchctl, for what jbLaunchctlInput is for in the rootless layout.
var rhLaunchctlInput = jbInput{"roothide-launchctl_1.2.0_iphoneos-arm64e.deb",
	"https://roothide.github.io/procursus/pool/main/iphoneos-arm64e/1900/launchctl/launchctl_1:1.2.0_iphoneos-arm64e.deb",
	"099b801916097498801d5d1981f07d4edbfa8b04273f9f196c19ed202e82d541"}

// The default sources: roothide's Procursus and its own repository, and the two 0.4 has.
const rhProcursusSources = "Types: deb\nURIs: https://roothide.github.io/procursus\nSuites: iphoneos-arm64e/1900\nComponents: main\n"
const rhSileoSources = "Types: deb\nURIs: https://roothide.github.io/\nSuites: ./\nComponents:\n\n" +
	"Types: deb\nURIs: https://repo.chariz.com/\nSuites: ./\nComponents:\n\n" +
	"Types: deb\nURIs: https://havoc.app/\nSuites: ./\nComponents:\n"

const rhPrefix = ".jbroot-"

var rhNameRE = regexp.MustCompile(`^\.jbroot-[0-9A-F]{16}$`)

// rhValid: libroothide's is_jbrand_value, the low byte the XOR of the other seven.
func rhValid(v uint64) bool {
	var c uint8
	for k := 1; k < 8; k++ {
		c ^= uint8(v >> (8 * k))
	}
	return c == uint8(v)
}

func rhIsName(name string) bool {
	if !rhNameRE.MatchString(name) {
		return false
	}
	var v uint64
	fmt.Sscanf(name[len(rhPrefix):], "%X", &v)
	return rhValid(v)
}

func rhNewName() (string, error) {
	var b [8]byte
	if _, err := rand.Read(b[:7]); err != nil {
		return "", err
	}
	v := binary.BigEndian.Uint64(b[:]) // the low byte is still 0
	var c uint8
	for k := 1; k < 8; k++ {
		c ^= uint8(v >> (8 * k))
	}
	return fmt.Sprintf("%s%016X", rhPrefix, v|uint64(c)), nil
}

func rhBundleDir(root string) string {
	return filepath.Join(root, "private/var/containers/Bundle/Application")
}
func rhSharedDir(root string) string {
	return filepath.Join(root, "private/var/mobile/Containers/Shared/AppGroup")
}

// The marker of a first unpacking not finished; it holds the jbroot's name.
func rhPending(root string) string { return filepath.Join(root, "private/var/.roothide-installing") }

// Where a jbroot goes while it is being deleted.
func rhRemoving(root string) string { return filepath.Join(root, "private/var/.roothide-removing") }

// rhFind names the jbroot in root ("" when there is none).
func rhFind(root string) string {
	entries, _ := os.ReadDir(rhBundleDir(root))
	for _, e := range entries {
		if e.IsDir() && rhIsName(e.Name()) {
			return e.Name()
		}
	}
	return ""
}

// rhGuest is the jbroot's path as iOS sees it.
func rhGuest(name string) string { return "/var/containers/Bundle/Application/" + name }

func rhInstalled(root string) bool {
	if _, err := os.Lstat(rhPending(root)); err == nil {
		return false
	}
	name := rhFind(root)
	return name != "" && isFile(filepath.Join(rhBundleDir(root), name, "Library/dpkg/status"))
}

// rhPresent: roothide's packages, or what is left of them, are in root.
func rhPresent(root string) bool {
	for _, p := range []string{rhPending(root), rhRemoving(root)} {
		if _, err := os.Lstat(p); err == nil {
			return true
		}
	}
	return rhFind(root) != ""
}

// jbPresent: rootless's packages, or what is left of them, are in root.
func jbPresent(root string) bool {
	for _, p := range []string{jbDir(root), jbRemoving(root), jbPending(root)} {
		if _, err := os.Lstat(p); err == nil {
			return true
		}
	}
	return false
}

func rhInstallOrRefresh(root, cache string, download bool) error {
	if jbPresent(root) {
		return errors.New("jb: the rootless packages are installed; remove them before turning roothide on")
	}
	if rhInstalled(root) {
		name := rhFind(root)
		jb := filepath.Join(rhBundleDir(root), name)
		jbRepairModes(jb, filepath.Join(cache, rhInputs[0].name), rhRel)
		if err := rhRefresh(root, jb, filepath.Join(rhSharedDir(root), name), name); err != nil {
			return err
		}
		jbLaunchctl(jb, cache, rhLaunchctlInput, download)
		return nil
	}
	fmt.Println("step packages")
	files := make([]string, len(rhInputs))
	for i, in := range rhInputs {
		p := filepath.Join(cache, in.name)
		if err := jbFetch(p, in.url, in.sha256, download); err != nil {
			return err
		}
		files[i] = p
	}
	// A cut-short unpacking starts over under the same name.
	name := ""
	if b, err := os.ReadFile(rhPending(root)); err == nil && rhIsName(strings.TrimSpace(string(b))) {
		name = strings.TrimSpace(string(b))
	} else if name, err = rhNewName(); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(rhPending(root)), 0o755); err != nil {
		return err
	}
	if err := os.WriteFile(rhPending(root), []byte(name+"\n"), 0o644); err != nil {
		return err
	}
	jb, sec := filepath.Join(rhBundleDir(root), name), filepath.Join(rhSharedDir(root), name)
	if err := rhUnpack(jb, sec, name, files[0], files[1]); err != nil {
		return err
	}
	if err := rhRefresh(root, jb, sec, name); err != nil {
		return err
	}
	jbLaunchctl(jb, cache, rhLaunchctlInput, download)
	return os.Remove(rhPending(root))
}

// rhRel maps an archive's name to one under the jbroot ("" for the jbroot itself).
func rhRel(name string) string { return strings.TrimLeft(path.Clean("/"+name), "/") }

// rhUnpack lays the jbroot out as Bootstrap's InstallBootstrap does: the bootstrap, var moved
// to the second directory (Bootstrap's reason: apps may write there), then the package manager.
func rhUnpack(jb, sec, name, bootstrap, managerDeb string) error {
	for _, d := range []string{jb, sec} {
		if err := os.RemoveAll(d); err != nil {
			return err
		}
		if err := os.MkdirAll(d, 0o755); err != nil {
			return err
		}
	}
	zr, wait, err := jbZstd(bootstrap)
	if err != nil {
		return err
	}
	if _, err := jbExtract(zr, jb, rhRel, "/"); err != nil {
		zr.Close()
		wait()
		return fmt.Errorf("jb: roothide bootstrap: %w", err)
	}
	zr.Close()
	if err := wait(); err != nil {
		return fmt.Errorf("jb: roothide bootstrap: zstd: %w", err)
	}
	if !isFile(filepath.Join(jb, "Library/dpkg/status")) || !isDir(filepath.Join(jb, "var")) {
		return errors.New("jb: the roothide bootstrap has no dpkg database or var")
	}

	// var and tmp go to the second directory; links in the jbroot lead there.
	if err := os.Rename(filepath.Join(jb, "var"), filepath.Join(sec, "var")); err != nil {
		return err
	}
	if err := os.Symlink("private/var", filepath.Join(jb, "var")); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Join(jb, "private"), 0o755); err != nil {
		return err
	}
	os.RemoveAll(filepath.Join(jb, "private/var"))
	secGuest := "/var/mobile/Containers/Shared/AppGroup/" + name
	if err := os.Symlink(secGuest+"/var", filepath.Join(jb, "private/var")); err != nil {
		return err
	}
	os.RemoveAll(filepath.Join(sec, "var/tmp"))
	if isDir(filepath.Join(jb, "tmp")) {
		if err := os.Rename(filepath.Join(jb, "tmp"), filepath.Join(sec, "var/tmp")); err != nil {
			return err
		}
	} else if err := os.MkdirAll(filepath.Join(sec, "var/tmp"), 0o777); err != nil {
		return err
	}
	os.RemoveAll(filepath.Join(jb, "tmp"))
	if err := os.Symlink("var/tmp", filepath.Join(jb, "tmp")); err != nil {
		return err
	}
	if err := os.Symlink(rhGuest(name), filepath.Join(sec, ".jbroot")); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Join(sec, "var/mobile/Library/Preferences"), 0o755); err != nil {
		return err
	}

	list, err := jbInstallDeb(jb, managerDeb, rhRel, "/")
	if err != nil {
		return err
	}
	if !jbHasApp(jb) {
		return errors.New("jb: the package manager's app is missing after unpacking")
	}
	if err := rhLinkMachO(jb, list); err != nil {
		return err
	}

	sources := filepath.Join(jb, "etc/apt/sources.list.d")
	if err := os.MkdirAll(sources, 0o755); err != nil {
		return err
	}
	// The bootstrap's own procursus.sources names rootless's Procursus.
	if err := jbWriteAtomic(filepath.Join(sources, "procursus.sources"), []byte(rhProcursusSources), 0o644); err != nil {
		return err
	}
	return jbWriteAtomic(filepath.Join(sources, "sileo.sources"), []byte(rhSileoSources), 0o644)
}

// rhLinkMachO gives each directory of the list (dpkg's paths, from the jbroot) that holds a
// Mach-O the ".jbroot" link roothide's dpkg would make there.
func rhLinkMachO(jb string, list []string) error {
	dirs := map[string]bool{}
	for _, p := range list {
		rel := strings.TrimPrefix(p, "/")
		if rel == "" || dirs[path.Dir(rel)] {
			continue
		}
		if isMachO(filepath.Join(jb, filepath.FromSlash(rel))) {
			dirs[path.Dir(rel)] = true
		}
	}
	for d := range dirs {
		if d == "." {
			continue
		}
		link := filepath.Join(jb, filepath.FromSlash(d), ".jbroot")
		target := strings.Repeat("../", strings.Count(d, "/")+1) + ".jbroot"
		if cur, err := os.Readlink(link); err == nil && cur == target {
			continue
		}
		os.Remove(link)
		if err := os.Symlink(target, link); err != nil {
			return err
		}
	}
	return nil
}

func isMachO(p string) bool {
	st, err := os.Lstat(p)
	if err != nil || !st.Mode().IsRegular() {
		return false
	}
	f, err := os.Open(p)
	if err != nil {
		return false
	}
	defer f.Close()
	var m [4]byte
	if _, err := io.ReadFull(f, m[:]); err != nil {
		return false
	}
	for _, magic := range [][4]byte{{0xcf, 0xfa, 0xed, 0xfe}, {0xce, 0xfa, 0xed, 0xfe}, {0xca, 0xfe, 0xba, 0xbe}} {
		if m == magic {
			return true
		}
	}
	return false
}

// The uicache stand-in: it wakes idroid-installd, which registers the jbroot's apps. roothide's
// shell sees the jbroot as /, so iOS's own files are under /rootfs.
// It waits until the installer has (idroid-installd.m says why).
const rhUicache = "#!/bin/sh\n" +
	"d=/rootfs/private/var/mobile/Media/iDroidInbox\n" +
	"[ -p $d/.wake ] || exit 0\n" +
	"r=$d/.uicache-$$\n" +
	": > $r 2>/dev/null || r=\n" +
	"printf '1' > $d/.wake 2>/dev/null || true\n" +
	"n=0\n" +
	"while [ -n \"$r\" ] && [ -e $r ] && [ $n -lt 600 ]; do /usr/bin/sleep 0.2; n=$((n+1)); done\n" +
	"[ -z \"$r\" ] || /usr/bin/rm -f $r\n" +
	"exit 0\n"

// rhRefresh is what every boot with roothide on does, as jbRefresh is for rootless: apt's and
// dpkg's directories, the virtual packages, and the helpers Sileo runs, which become
// idroid-pkgclient (it asks idroid-installd's package service).
func rhRefresh(root, jb, sec, name string) error {
	for _, rel := range []string{"Library/dpkg/info", "Library/dpkg/updates", "Library/dpkg/triggers"} {
		if err := os.MkdirAll(filepath.Join(jb, rel), 0o755); err != nil {
			return err
		}
	}
	v := filepath.Join(sec, "var")
	for _, rel := range []string{"lib/apt/lists/partial", "cache/apt/archives/partial", "log/apt"} {
		if err := os.MkdirAll(filepath.Join(v, rel), 0o755); err != nil {
			return err
		}
	}
	for _, rel := range []string{"lib/apt/sileolists/partial", "tmp"} {
		if err := os.MkdirAll(filepath.Join(v, rel), 0o777); err != nil {
			return err
		}
	}
	for _, rel := range []string{"lib/apt/sileolists", "lib/apt/sileolists/partial"} {
		os.Chmod(filepath.Join(v, rel), 0o777)
	}
	// The packages' tmp is sticky, as /tmp is (rootless's in jbRefresh).
	os.Chmod(filepath.Join(v, "tmp"), 0o777)
	jbGuestMode(filepath.Join(v, "tmp"), 0o1777, true)
	if err := jbVirtualPackages(root, filepath.Join(jb, "Library/dpkg/status"), "iphoneos-arm64e"); err != nil {
		return err
	}
	if err := jbIrisinTrigger(jb, false); err != nil {
		return err
	}

	usrBin, sbin := filepath.Join(jb, "usr/bin"), filepath.Join(jb, "sbin")
	wrappers := map[string][]byte{filepath.Join(usrBin, "uicache"): []byte(rhUicache)}
	if client, err := os.ReadFile(filepath.Join(root, "usr/libexec/idroid-pkgclient")); err == nil {
		targets := []string{filepath.Join(usrBin, "sbreload"), filepath.Join(usrBin, "ldrestart"),
			filepath.Join(sbin, "reboot"), filepath.Join(usrBin, "launchctl")}
		if isDir(filepath.Join(jb, "Applications/Sileo.app")) {
			targets = append(targets, filepath.Join(jb, "Applications/Sileo.app/giveMeRoot"))
		}
		for _, t := range targets {
			wrappers[t] = client
		}
	}
	if err := jbDivertAs(jb, "/", wrappers); err != nil {
		return err
	}
	for t, b := range wrappers {
		if err := jbWrapper(t, b); err != nil {
			return err
		}
	}
	return nil
}

// rhRemove takes the jbroot and its second directory away (renamed first, so a removal cut
// short is finished at the next start), with the marker of an unfinished unpacking.
func rhRemove(root string) error {
	gone := rhRemoving(root)
	names := map[string]bool{}
	if b, err := os.ReadFile(rhPending(root)); err == nil && rhIsName(strings.TrimSpace(string(b))) {
		names[strings.TrimSpace(string(b))] = true
	}
	for _, dir := range []string{rhBundleDir(root), rhSharedDir(root)} {
		entries, _ := os.ReadDir(dir)
		for _, e := range entries {
			if rhIsName(e.Name()) {
				names[e.Name()] = true
			}
		}
	}
	if len(names) > 0 {
		if err := os.MkdirAll(gone, 0o755); err != nil {
			return err
		}
	}
	for name := range names {
		for i, dir := range []string{rhBundleDir(root), rhSharedDir(root)} {
			p := filepath.Join(dir, name)
			if _, err := os.Lstat(p); os.IsNotExist(err) {
				continue
			}
			if err := os.Rename(p, filepath.Join(gone, fmt.Sprintf("%d%s", i, name))); err != nil {
				return err
			}
		}
	}
	if err := os.Remove(rhPending(root)); err != nil && !os.IsNotExist(err) {
		return err
	}
	return os.RemoveAll(gone)
}
