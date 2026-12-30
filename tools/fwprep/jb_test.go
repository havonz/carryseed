// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

type tarEntry struct {
	name, body, link string
	dir              bool
	mode             int64
}

func makeTar(t *testing.T, entries []tarEntry) []byte {
	t.Helper()
	var b bytes.Buffer
	tw := tar.NewWriter(&b)
	for _, e := range entries {
		h := &tar.Header{Name: e.name, Mode: e.mode}
		switch {
		case e.dir:
			h.Typeflag = tar.TypeDir
		case e.link != "":
			h.Typeflag, h.Linkname = tar.TypeSymlink, e.link
		default:
			h.Typeflag, h.Size = tar.TypeReg, int64(len(e.body))
		}
		if h.Mode == 0 {
			h.Mode = 0o755
		}
		if err := tw.WriteHeader(h); err != nil {
			t.Fatal(err)
		}
		if h.Typeflag == tar.TypeReg {
			tw.Write([]byte(e.body))
		}
	}
	tw.Close()
	return b.Bytes()
}

func gz(b []byte) []byte {
	var out bytes.Buffer
	w := gzip.NewWriter(&out)
	w.Write(b)
	w.Close()
	return out.Bytes()
}

func makeDeb(control, data []byte) []byte {
	var b bytes.Buffer
	b.WriteString("!<arch>\n")
	member := func(name string, body []byte) {
		fmt.Fprintf(&b, "%-16s%-12s%-6s%-6s%-8s%-10d`\n", name, "0", "0", "0", "100644", len(body))
		b.Write(body)
		if len(body)%2 == 1 {
			b.WriteByte('\n')
		}
	}
	member("debian-binary", []byte("2.0\n"))
	member("control.tar.gz", control)
	member("data.tar.gz", data)
	return b.Bytes()
}

func sum(b []byte) string {
	h := sha256.Sum256(b)
	return hex.EncodeToString(h[:])
}

// A fake bootstrap and Sileo package, with jbInputs pointing at them.
func fakeInputs(t *testing.T, cache string) {
	t.Helper()
	boot := makeTar(t, []tarEntry{
		{name: "./var/jb/", dir: true},
		{name: "./var/jb/bin/", dir: true},
		{name: "./var/jb/bin/sh", body: "sh"},
		{name: "./var/jb/usr/bin/", dir: true},
		{name: "./var/jb/usr/bin/dpkg", body: "dpkg"},
		{name: "./var/jb/usr/bin/launchctl", body: "stock launchctl"},
		{name: "./var/jb/Library/dpkg/", dir: true},
		{name: "./var/jb/Library/dpkg/status", body: "Package: dpkg\nStatus: install ok installed\nVersion: 1\n" +
			"Package: launchctl\nStatus: install ok installed\nVersion: 1.0\n", mode: 0o644},
		{name: "./var/jb/Library/MobileSubstrate/DynamicLibraries/", dir: true},
		{name: "./var/jb/Library/MobileSubstrate/DynamicLibraries/A.dylib", body: "tweak"},
		{name: "./var/jb/../escape", body: "no"},
		{name: "./etc/outside", body: "no"},
		{name: "./var/jb/usr/bin/sh-link", link: "/var/jb/bin/sh"},
	})
	ctl := gz(makeTar(t, []tarEntry{{name: "./control", body: "Package: org.coolstar.sileo\nVersion: 2.5.1\n", mode: 0o644}}))
	data := gz(makeTar(t, []tarEntry{
		{name: "./var/jb/Applications/Sileo.app/", dir: true},
		{name: "./var/jb/Applications/Sileo.app/Sileo", body: "sileo"},
		{name: "./var/jb/Applications/Sileo.app/giveMeRoot", body: "stock"},
	}))
	deb := makeDeb(ctl, data)
	os.MkdirAll(cache, 0o755)
	os.WriteFile(filepath.Join(cache, "bootstrap.tar"), boot, 0o644)
	os.WriteFile(filepath.Join(cache, "sileo.deb"), deb, 0o644)
	saved := jbInputs
	t.Cleanup(func() { jbInputs = saved })
	jbInputs = []struct{ name, url, sha256 string }{
		{"bootstrap.tar", "https://invalid/bootstrap.tar", sum(boot)},
		{"sileo.deb", "https://invalid/sileo.deb", sum(deb)},
	}
}

func read(t *testing.T, p string) string {
	t.Helper()
	b, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func TestJBInstallAndRefresh(t *testing.T) {
	dir := t.TempDir()
	root, cache := filepath.Join(dir, "root"), filepath.Join(dir, "cache")
	fakeInputs(t, cache)
	os.MkdirAll(filepath.Join(root, "usr/libexec"), 0o755)
	os.WriteFile(filepath.Join(root, "usr/libexec/idroid-pkgclient"), []byte("CLIENT"), 0o755)
	os.WriteFile(filepath.Join(root, "usr/libexec/libroot.dylib"), []byte("LIBROOT"), 0o755)

	if err := jbInstallOrRefresh(root, cache, false); err != nil {
		t.Fatal(err)
	}
	jb := jbDir(root)
	if !jbInstalled(root) {
		t.Fatal("not installed after the first run")
	}
	for _, p := range []string{"escape", "../escape"} {
		if _, err := os.Lstat(filepath.Join(jb, p)); err == nil {
			t.Fatalf("%s escaped", p)
		}
	}
	if _, err := os.Lstat(filepath.Join(root, "etc/outside")); err == nil {
		t.Fatal("an entry outside var/jb was unpacked")
	}
	status := read(t, filepath.Join(jb, "Library/dpkg/status"))
	for _, want := range []string{"Package: org.coolstar.sileo\nStatus: install ok installed\n",
		"Package: firmware\n", "Package: cy+os.ios\n", "Package: launchctl\nStatus: hold ok installed\n",
		"Version: 99:1.2.0-idroid", "Version: 1\n\nPackage: launchctl"} {
		if !strings.Contains(status, want) {
			t.Fatalf("status lacks %q:\n%s", want, status)
		}
	}
	if _, err := os.Stat(filepath.Join(jb, "Library/dpkg/info/cy+os.ios.list")); err != nil {
		t.Fatal("virtual package has no list:", err)
	}
	list := read(t, filepath.Join(jb, "Library/dpkg/info/org.coolstar.sileo.list"))
	if !strings.Contains(list, "/var/jb/Applications/Sileo.app/Sileo\n") {
		t.Fatalf("list: %s", list)
	}
	for _, p := range []string{"usr/bin/sbreload", "usr/bin/ldrestart", "sbin/reboot", "usr/bin/launchctl",
		"Applications/Sileo.app/giveMeRoot"} {
		if got := read(t, filepath.Join(jb, p)); got != "CLIENT" {
			t.Fatalf("%s is %q, not the client", p, got)
		}
	}
	if !strings.Contains(read(t, filepath.Join(jb, "usr/bin/uicache")), "> $d/.wake") {
		t.Fatal("uicache stand-in missing")
	}
	if !strings.Contains(read(t, filepath.Join(jb, "etc/zshenv")), "/var/jb/usr/bin:/var/jb/bin") {
		t.Fatal("zshenv missing")
	}
	os.WriteFile(filepath.Join(jb, "etc/zshenv"), []byte("mine\n"), 0o644)
	// Each stand-in is diverted, so a package upgrade installs its copy beside it.
	div := read(t, filepath.Join(jb, "Library/dpkg/diversions"))
	for _, p := range []string{"usr/bin/uicache", "usr/bin/sbreload", "usr/bin/ldrestart", "sbin/reboot",
		"usr/bin/launchctl", "Applications/Sileo.app/giveMeRoot"} {
		if want := "/var/jb/" + p + "\n/var/jb/" + p + ".distrib\n:\n"; !strings.Contains(div, want) {
			t.Fatalf("no diversion for %s in %q", p, div)
		}
	}
	if got := read(t, filepath.Join(jb, "Applications/Sileo.app/giveMeRoot.distrib")); got != "stock" {
		t.Fatalf("packaged giveMeRoot moved aside as %q", got)
	}
	if read(t, filepath.Join(jb, "usr/lib/libroot.dylib")) != "LIBROOT" {
		t.Fatal("libroot.dylib missing")
	}
	if want := "/var/jb/usr/lib/libroot.dylib\n/var/jb/usr/lib/libroot.dylib.distrib\n:\n"; !strings.Contains(div, want) {
		t.Fatalf("no diversion for libroot in %q", div)
	}
	if l, _ := os.Readlink(filepath.Join(jb, "Library/MobileSubstrate/DynamicLibraries")); l != "/var/jb/usr/lib/TweakInject" {
		t.Fatalf("DynamicLibraries -> %q", l)
	}
	if read(t, filepath.Join(jb, "usr/lib/TweakInject/A.dylib")) != "tweak" {
		t.Fatal("tweak not moved")
	}
	if l, _ := os.Readlink(filepath.Join(root, "bin/sh")); l != "/var/jb/bin/sh" {
		t.Fatalf("/bin/sh -> %q", l)
	}
	if _, err := os.Stat(filepath.Join(jb, "etc/apt/sources.list.d/procursus.sources")); err != nil {
		t.Fatal(err)
	}

	// What the user removed stays removed; a second run only refreshes.
	os.RemoveAll(filepath.Join(jb, "Applications/Sileo.app"))
	os.Remove(filepath.Join(jb, "usr/bin/dpkg"))
	os.Remove(filepath.Join(cache, "bootstrap.tar"))
	if err := jbInstallOrRefresh(root, cache, false); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(jb, "Applications/Sileo.app")); err == nil {
		t.Fatal("removed Sileo.app came back")
	}
	if _, err := os.Stat(filepath.Join(jb, "usr/bin/dpkg")); err == nil {
		t.Fatal("removed file came back")
	}
	again := read(t, filepath.Join(jb, "Library/dpkg/status"))
	if strings.Count(again, "Package: firmware\n") != 1 {
		t.Fatal("virtual package added twice")
	}
	if read(t, filepath.Join(jb, "etc/zshenv")) != "mine\n" {
		t.Fatal("the user's zshenv was replaced")
	}
	if got := read(t, filepath.Join(jb, "Library/dpkg/diversions")); strings.Count(got, "/var/jb/usr/bin/uicache\n") != 1 {
		t.Fatalf("diversion added twice: %q", got)
	}
	if strings.Count(read(t, filepath.Join(jb, "Library/dpkg/diversions")), "/var/jb/usr/lib/libroot.dylib\n") != 1 {
		t.Fatal("libroot diversion added twice")
	}
	if read(t, filepath.Join(jb, "usr/lib/libroot.dylib")) != "LIBROOT" {
		t.Fatal("libroot.dylib was dropped on refresh")
	}
}

func TestJBEssentialAcceptsInstalledIrisin(t *testing.T) {
	for _, tc := range []struct {
		name, arch, manager string
		wantIrisin          bool
	}{
		{"rootless", "iphoneos-arm64", "Package: wiki.qaq.irisin\nStatus: install ok installed\nVersion: 5.2.2\n", true},
		{"roothide", "iphoneos-arm64e", "Package: wiki.qaq.irisin\nStatus: install ok installed\nVersion: 5.2.2\n", true},
		{"sileo only", "iphoneos-arm64", "Package: org.coolstar.sileo\nStatus: install ok installed\nVersion: 2.5.1\n", false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			status := filepath.Join(t.TempDir(), "status")
			original := "Package: essential\nStatus: install ok installed\n" +
				"Depends: bootstrap, org.coolstar.sileo (>= 2.1) | xyz.willy.zebra | cydia | openssh-server\n" +
				"Pre-Depends: dpkg (>= 1.19.0)\n\n" + tc.manager
			if err := os.WriteFile(status, []byte(original), 0o644); err != nil {
				t.Fatal(err)
			}
			for range 2 {
				if err := jbVirtualPackages(filepath.Dir(status), status, tc.arch); err != nil {
					t.Fatal(err)
				}
			}
			got := read(t, status)
			want := " | openssh-server | wiki.qaq.irisin\n"
			if strings.Contains(got, want) != tc.wantIrisin || strings.Count(got, want) > 1 {
				t.Fatalf("essential manager alternatives: %q", got)
			}
			if !strings.Contains(got, "Pre-Depends: dpkg (>= 1.19.0)\n") ||
				!strings.Contains(got, "Package: "+strings.Fields(tc.manager)[1]+"\n") {
				t.Fatalf("other package metadata changed: %q", got)
			}
		})
	}
}

func TestJBIrisinTrigger(t *testing.T) {
	for _, tc := range []struct {
		name, daemon, shell, uicache string
		rootless                     bool
	}{
		{"rootless", "/var/jb/usr/libexec/irisind", "/var/jb/bin/sh", "/var/jb/usr/bin/uicache", true},
		{"roothide", "/usr/libexec/irisind", "/bin/sh", "/usr/bin/uicache", false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			jb := t.TempDir()
			dpkg := filepath.Join(jb, "Library/dpkg")
			if err := os.MkdirAll(filepath.Join(dpkg, "triggers"), 0o755); err != nil {
				t.Fatal(err)
			}
			status := filepath.Join(dpkg, "status")
			if err := os.WriteFile(status, []byte("Package: launchctl\nStatus: hold ok installed\nVersion: 1\n\nPackage: wiki.qaq.irisin\nStatus: install ok installed\nVersion: 5.2.1\n"), 0o644); err != nil {
				t.Fatal(err)
			}
			file := filepath.Join(dpkg, "triggers/File")
			if err := os.WriteFile(file, []byte("/Applications uikittools"), 0o644); err != nil {
				t.Fatal(err)
			}
			for range 2 {
				if err := jbIrisinTrigger(jb, tc.rootless); err != nil {
					t.Fatal(err)
				}
			}
			if got := read(t, status); strings.Count(got, "Package: carryseed-irisin-refresh\n") != 1 {
				t.Fatalf("virtual package: %q", got)
			}
			if got := read(t, file); got != "/Applications uikittools\n"+tc.daemon+" carryseed-irisin-refresh/noawait\n" {
				t.Fatalf("file interests: %q", got)
			}
			info := filepath.Join(dpkg, "info/carryseed-irisin-refresh")
			if got := read(t, info+".triggers"); got != "interest-noawait "+tc.daemon+"\n" {
				t.Fatalf("trigger: %q", got)
			}
			if got := read(t, info+".postinst"); !strings.Contains(got, tc.uicache+" -a\n") || !strings.HasPrefix(got, "#!"+tc.shell+"\n") {
				t.Fatalf("postinst: %q", got)
			}
		})
	}
}

func TestJBIrisinTriggerSkipsSileo(t *testing.T) {
	jb := t.TempDir()
	dpkg := filepath.Join(jb, "Library/dpkg")
	if err := os.MkdirAll(dpkg, 0o755); err != nil {
		t.Fatal(err)
	}
	status := filepath.Join(dpkg, "status")
	if err := os.WriteFile(status, []byte("Package: org.coolstar.sileo\nStatus: install ok installed\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := jbIrisinTrigger(jb, true); err != nil {
		t.Fatal(err)
	}
	if got := read(t, status); strings.Contains(got, "carryseed-irisin-refresh") {
		t.Fatalf("Sileo status changed: %q", got)
	}
	if _, err := os.Stat(filepath.Join(dpkg, "triggers/File")); !os.IsNotExist(err) {
		t.Fatalf("Sileo triggers changed: %v", err)
	}
}

// A diversions file of the user's (no final newline) keeps its entries; ours follow.
func TestJBDivertKeepsExisting(t *testing.T) {
	jb := t.TempDir()
	os.MkdirAll(filepath.Join(jb, "Library/dpkg"), 0o755)
	os.MkdirAll(filepath.Join(jb, "usr/bin"), 0o755)
	db := filepath.Join(jb, "Library/dpkg/diversions")
	os.WriteFile(db, []byte("/var/jb/usr/bin/x\n/var/jb/usr/bin/x.real\npkg"), 0o644)
	os.WriteFile(filepath.Join(jb, "usr/bin/uicache"), []byte("packaged"), 0o755)
	w := map[string][]byte{filepath.Join(jb, "usr/bin/uicache"): []byte("ours")}
	for i := 0; i < 2; i++ {
		if err := jbDivert(jb, w); err != nil {
			t.Fatal(err)
		}
	}
	want := "/var/jb/usr/bin/x\n/var/jb/usr/bin/x.real\npkg\n/var/jb/usr/bin/uicache\n/var/jb/usr/bin/uicache.distrib\n:\n"
	if got := read(t, db); got != want {
		t.Fatalf("diversions %q", got)
	}
	if read(t, filepath.Join(jb, "usr/bin/uicache.distrib")) != "packaged" {
		t.Fatal("packaged uicache not moved aside")
	}
}

func TestJBInterruptedFirstInstallIsRedone(t *testing.T) {
	dir := t.TempDir()
	root, cache := filepath.Join(dir, "root"), filepath.Join(dir, "cache")
	fakeInputs(t, cache)
	jb := jbDir(root)
	os.MkdirAll(filepath.Join(jb, "Library/dpkg"), 0o755)
	os.WriteFile(filepath.Join(jb, "Library/dpkg/status"), []byte("Package: partial\n"), 0o644)
	os.WriteFile(jbPending(root), nil, 0o644)
	if jbInstalled(root) {
		t.Fatal("a cut-short install counts as installed")
	}
	if err := jbInstallOrRefresh(root, cache, false); err != nil {
		t.Fatal(err)
	}
	if !jbInstalled(root) || !isDir(filepath.Join(jb, "Applications/Sileo.app")) {
		t.Fatal("not redone")
	}
}

func TestJBRefusesWrongArchive(t *testing.T) {
	dir := t.TempDir()
	root, cache := filepath.Join(dir, "root"), filepath.Join(dir, "cache")
	fakeInputs(t, cache)
	os.WriteFile(filepath.Join(cache, "sileo.deb"), []byte("tampered"), 0o644)
	if err := jbInstallOrRefresh(root, cache, false); err == nil {
		t.Fatal("a file that is not the pinned one was used")
	}
	if _, err := os.Stat(jbDir(root)); err == nil {
		t.Fatal("unpacked before every input was checked")
	}
}

func TestJBRemove(t *testing.T) {
	root, cache := t.TempDir(), t.TempDir()
	jb := jbDir(root)
	for _, d := range []string{"usr/bin", "Library/dpkg", "Applications/Sileo.app"} {
		if err := os.MkdirAll(filepath.Join(jb, d), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	os.WriteFile(filepath.Join(jb, "Library/dpkg/status"), []byte("Package: x\n"), 0o644)
	// A read-only directory, as packages sometimes leave.
	os.Chmod(filepath.Join(jb, "usr/bin"), 0o555)
	os.MkdirAll(filepath.Join(root, "bin"), 0o755)
	os.Symlink("/var/jb/bin/sh", filepath.Join(root, "bin/sh"))
	os.MkdirAll(filepath.Join(root, "private/var/idroid"), 0o755)
	os.WriteFile(filepath.Join(root, "private/var/idroid/safe-mode.txt"), nil, 0o644)
	os.WriteFile(filepath.Join(root, "private/var/idroid/jb-apps.plist"), nil, 0o644)
	os.WriteFile(filepath.Join(root, "private/var/mobile-file"), nil, 0o644)
	os.WriteFile(filepath.Join(cache, jbInputs[0].name), []byte("archive"), 0o644)

	if err := jbRemove(root, cache); err != nil {
		t.Fatal(err)
	}
	for _, p := range []string{jb, jbRemoving(root), filepath.Join(root, "bin/sh"),
		filepath.Join(root, "private/var/idroid/safe-mode.txt"), cache} {
		if _, err := os.Lstat(p); !os.IsNotExist(err) {
			t.Errorf("%s is still there", p)
		}
	}
	// What is not the packages' stays: idroid-installd still needs its records of their apps.
	for _, p := range []string{filepath.Join(root, "private/var/idroid/jb-apps.plist"), filepath.Join(root, "private/var/mobile-file")} {
		if _, err := os.Lstat(p); err != nil {
			t.Errorf("%s is gone: %v", p, err)
		}
	}
	if jbInstalled(root) {
		t.Error("still reported installed")
	}
	// Nothing left to remove is not an error.
	if err := jbRemove(root, cache); err != nil {
		t.Fatal(err)
	}
}

func TestJBRemoveFinishesCutShortRemoval(t *testing.T) {
	root, cache := t.TempDir(), t.TempDir()
	gone := jbRemoving(root)
	os.MkdirAll(filepath.Join(gone, "usr/lib"), 0o755)
	if err := jbRemove(root, cache); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(gone); !os.IsNotExist(err) {
		t.Error("the set-aside /var/jb is still there")
	}
}

func TestJBRemoveKeepsOtherShell(t *testing.T) {
	root, cache := t.TempDir(), t.TempDir()
	os.MkdirAll(filepath.Join(root, "bin"), 0o755)
	os.Symlink("/usr/bin/other-sh", filepath.Join(root, "bin/sh"))
	if err := jbRemove(root, cache); err != nil {
		t.Fatal(err)
	}
	if target, err := os.Readlink(filepath.Join(root, "bin/sh")); err != nil || target != "/usr/bin/other-sh" {
		t.Errorf("/bin/sh changed: %q %v", target, err)
	}
}

// The real launchctl: only the program leaves the pinned package, for jbLaunchctlRel; a
// package that is not the pinned one, or missing with no download, leaves nothing and no error.
func TestJBLaunchctl(t *testing.T) {
	jb, cache := filepath.Join(t.TempDir(), "jb"), t.TempDir()
	if err := os.MkdirAll(jb, 0o755); err != nil {
		t.Fatal(err)
	}
	deb := makeDeb(gz(makeTar(t, []tarEntry{{name: "./control", body: "Package: launchctl\n", mode: 0o644}})),
		gz(makeTar(t, []tarEntry{
			{name: "./var/jb/usr/share/doc/launchctl/LICENSE", body: "text", mode: 0o644},
			{name: "./var/jb/usr/bin/launchctl", body: "the program", mode: 0o755},
		})))
	in := jbInput{"launchctl.deb", "https://example.invalid/launchctl.deb", sum(deb)}
	dst := filepath.Join(jb, jbLaunchctlRel)

	jbLaunchctl(jb, cache, in, false)
	if isFile(dst) {
		t.Fatal("a program came from nowhere")
	}
	if err := os.WriteFile(filepath.Join(cache, in.name), []byte("another file"), 0o644); err != nil {
		t.Fatal(err)
	}
	jbLaunchctl(jb, cache, in, false)
	if isFile(dst) {
		t.Fatal("a file that is not the pinned one was unpacked")
	}
	if err := os.WriteFile(filepath.Join(cache, in.name), deb, 0o644); err != nil {
		t.Fatal(err)
	}
	jbLaunchctl(jb, cache, in, false)
	if got := read(t, dst); got != "the program" {
		t.Fatalf("launchctl holds %q", got)
	}
	if st, err := os.Stat(dst); err != nil || st.Mode().Perm() != 0o755 {
		t.Fatalf("launchctl's mode: %v %v", st, err)
	}
	if isFile(filepath.Join(jb, "usr/share/doc/launchctl/LICENSE")) || isFile(filepath.Join(jb, "usr/bin/launchctl")) {
		t.Fatal("more than the program was unpacked")
	}
}
