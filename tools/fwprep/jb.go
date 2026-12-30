// SPDX-License-Identifier: GPL-3.0-or-later

// fwprep jb: the rootless packages (a package manager and the Procursus bootstrap) under the root's
// /private/var/jb, which the Mac app's Settings turns on (docker/entrypoint.sh runs this at
// every boot where it is on). The first time, it downloads the two upstream archives, checked
// against fixed SHA-256 sums, and unpacks them; after that it only refreshes what Carryseed
// manages there (the helpers Sileo calls, the dpkg database's virtual packages, the tweak
// directories, libroot.dylib), so what the user removed stays removed.
//
//	fwprep jb -root DIR -cache DIR [-offline] [-roothide]
//	fwprep jb -remove -root DIR -cache DIR
//	fwprep jb -status -root DIR
//
// -roothide is the other way of packages, in a jbroot (rh.go); the two never share a root.
//
// The work is iDroid#2113's (its scripts/build-sileo.sh and the app's SileoBootstrap.java), done
// here at boot instead of at build time: the archives are not part of the app.
package main

import (
	"archive/tar"
	"bufio"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"

	"github.com/ulikunitz/xz"
)

// The upstream inputs: the bootstrap as iDroid#2113 pins it, and the package manager. Since
// 0.10 that is Irisin (github.com/Lakr233/Irisin, MIT), from its own release; iDroid#2113's
// was Sileo 2.5.1, which a device set up before 0.10 keeps (what Sileo needs stays below).
var jbInputs = []struct{ name, url, sha256 string }{
	{"bootstrap-iphoneos-arm64.tar.zst",
		"https://apt.procurs.us/bootstraps/1900/bootstrap-iphoneos-arm64.tar.zst",
		"8354c3aa1ecdad8ebc47d9a76dfca6f830a2b757278068bd33b98bf1d638a9cb"},
	{"wiki.qaq.irisin_5.2.2_iphoneos-arm64.deb",
		"https://github.com/Lakr233/Irisin/releases/download/v5.2.2/wiki.qaq.irisin_5.2.2_iphoneos-arm64.deb",
		"d018308216dba42ee084eea5a18617efee920c101fa2736b1c53690eb726111c"},
}

// jbHasApp tells whether the package manager's package left an app in jb's Applications.
func jbHasApp(jb string) bool {
	apps, _ := filepath.Glob(filepath.Join(jb, "Applications", "*.app"))
	return len(apps) > 0
}

// Procursus's launchctl, which the packages' own usr/bin/launchctl (ours, idroid-pkgclient)
// hands every command but the restarts to, and which idroid-installd loads the packages'
// LaunchDaemons with. Only the program is taken from the package, to jbLaunchctlRel.
type jbInput struct{ name, url, sha256 string }

var jbLaunchctlInput = jbInput{"launchctl_1.2.0_iphoneos-arm64.deb",
	"https://apt.procurs.us/pool/main/iphoneos-arm64-rootless/1900/launchctl/launchctl_1:1.2.0_iphoneos-arm64.deb",
	"b8f715bc0cbccae2adac1d208707c760130568fbc3387054f4c981564bdd8bda"}

const jbLaunchctlRel = "usr/libexec/idroid/launchctl"

// jbLaunchctl puts the pinned package's launchctl at jbLaunchctlRel when it is not there. A
// failure (no network on the boot that would fetch it) is only told: without the program the
// packages' launchctl does nothing, as it did before 0.10, and the next boot tries again.
func jbLaunchctl(jb, cache string, in jbInput, download bool) {
	if !isDir(jb) || isFile(filepath.Join(jb, jbLaunchctlRel)) {
		return
	}
	if err := jbPutLaunchctl(jb, cache, in, download); err != nil {
		fmt.Fprintln(os.Stderr, "jb: launchctl not set up:", err)
	}
}

func jbPutLaunchctl(jb, cache string, in jbInput, download bool) error {
	deb := filepath.Join(cache, in.name)
	if err := jbFetch(deb, in.url, in.sha256, download); err != nil {
		return err
	}
	_, data, err := jbDebMembers(deb)
	if err != nil {
		return err
	}
	var r io.Reader
	if strings.HasSuffix(data.name, ".zst") {
		tmp := deb + ".data.tar.zst"
		if err := os.WriteFile(tmp, data.body, 0o644); err != nil {
			return err
		}
		defer os.Remove(tmp)
		zr, wait, err := jbZstd(tmp)
		if err != nil {
			return err
		}
		defer wait()
		defer zr.Close()
		r = zr
	} else if r, err = jbDecompress(data.name, bytes.NewReader(data.body)); err != nil {
		return err
	}
	tr := tar.NewReader(r)
	for {
		h, err := tr.Next()
		if err != nil {
			return fmt.Errorf("jb: %s has no usr/bin/launchctl: %w", in.name, err)
		}
		if h.Typeflag != tar.TypeReg || !strings.HasSuffix(path.Clean("/"+h.Name), "/usr/bin/launchctl") {
			continue
		}
		dst := filepath.Join(jb, jbLaunchctlRel)
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			return err
		}
		// Whole or not there: a cut-short copy must not pass for the program.
		if err := jbWriteFrom(dst+".new", tr, 0o755); err != nil {
			os.Remove(dst + ".new")
			return err
		}
		return os.Rename(dst+".new", dst)
	}
}

func jbCmd(args []string) error {
	fs := flag.NewFlagSet("jb", flag.ExitOnError)
	root := fs.String("root", "", "the root ikernel boots")
	cache := fs.String("cache", "", "where the downloaded archives are kept")
	offline := fs.Bool("offline", false, "use only the archives already in -cache")
	remove := fs.Bool("remove", false, "remove the packages (rootless or roothide) and the downloads instead")
	roothide := fs.Bool("roothide", false, "roothide's packages in a jbroot instead of rootless's /var/jb")
	status := fs.Bool("status", false, "print which packages are installed: \"rootless /var/jb\", \"roothide JBROOT\" or nothing")
	fs.Parse(args)
	if *root == "" || (*cache == "" && !*status) {
		return errors.New("jb: -root and -cache are required")
	}
	switch {
	case *status:
		if jbPresent(*root) {
			fmt.Println("rootless /var/jb")
		} else if name := rhFind(*root); name != "" {
			fmt.Println("roothide " + rhGuest(name))
		} else if rhPresent(*root) {
			fmt.Println("roothide")
		}
		return nil
	case *remove:
		if err := rhRemove(*root); err != nil {
			return err
		}
		return jbRemove(*root, *cache)
	case *roothide:
		return rhInstallOrRefresh(*root, *cache, !*offline)
	}
	if rhPresent(*root) {
		return errors.New("jb: the roothide packages are installed; remove them before turning rootless on")
	}
	return jbInstallOrRefresh(*root, *cache, !*offline)
}

func jbDir(root string) string     { return filepath.Join(root, "private/var/jb") }
func jbPending(root string) string { return filepath.Join(root, "private/var/.sileo-installing") }

// Where /var/jb goes while it is being deleted, so iOS never sees half of it.
func jbRemoving(root string) string { return filepath.Join(root, "private/var/.jb-removing") }

// jbRemove takes away what the rootless packages put in the root, before iOS starts: /var/jb
// (every package, tweak, Sileo and its sources, the dpkg database), the /bin/sh link made for
// maintainer scripts, the markers, and the downloaded archives in cache. /var/jb is first
// renamed, so a removal cut short is finished at the next start. The apps the packages brought
// are taken off the Home Screen by idroid-installd once iOS is up and /var/jb is gone.
func jbRemove(root, cache string) error {
	jb, gone := jbDir(root), jbRemoving(root)
	if _, err := os.Lstat(jb); err == nil {
		if err := os.RemoveAll(gone); err != nil {
			return err
		}
		if err := os.Rename(jb, gone); err != nil {
			return err
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	binSh := filepath.Join(root, "bin/sh")
	if target, err := os.Readlink(binSh); err == nil && target == "/var/jb/bin/sh" {
		if err := os.Remove(binSh); err != nil {
			return err
		}
	}
	for _, p := range []string{jbPending(root), filepath.Join(root, "private/var/idroid/safe-mode.txt"),
		filepath.Join(root, "private/var/idroid/safe-mode.txt.part")} {
		if err := os.Remove(p); err != nil && !os.IsNotExist(err) {
			return err
		}
	}
	if err := os.RemoveAll(cache); err != nil {
		return err
	}
	return os.RemoveAll(gone)
}

// Installed: the dpkg database is there and no first unpacking was cut short.
func jbInstalled(root string) bool {
	if _, err := os.Lstat(jbPending(root)); err == nil {
		return false
	}
	jb := jbDir(root)
	return isFile(filepath.Join(jb, "Library/dpkg/status")) || isFile(filepath.Join(jb, ".installed_dopamine"))
}

func isFile(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.Mode().IsRegular()
}

func jbInstallOrRefresh(root, cache string, download bool) error {
	jb := jbDir(root)
	if !jbInstalled(root) {
		fmt.Println("step packages")
		files := make([]string, len(jbInputs))
		for i, in := range jbInputs {
			p := filepath.Join(cache, in.name)
			if err := jbFetch(p, in.url, in.sha256, download); err != nil {
				return err
			}
			files[i] = p
		}
		// The archive can bring dpkg's status long before its last entry: until the marker goes,
		// a cut-short unpacking is done again at the next boot.
		if err := os.MkdirAll(filepath.Dir(jbPending(root)), 0o755); err != nil {
			return err
		}
		if err := os.WriteFile(jbPending(root), nil, 0o644); err != nil {
			return err
		}
		if err := jbUnpack(jb, files[0], files[1]); err != nil {
			return err
		}
		if err := jbRefresh(root, jb); err != nil {
			return err
		}
		jbLaunchctl(jb, cache, jbLaunchctlInput, download)
		return os.Remove(jbPending(root))
	}
	jbRepairModes(jb, filepath.Join(cache, jbInputs[0].name), jbRel)
	if err := jbRefresh(root, jb); err != nil {
		return err
	}
	jbLaunchctl(jb, cache, jbLaunchctlInput, download)
	return nil
}

// jbFetch makes sure path holds the file with that SHA-256, downloading it when allowed.
func jbFetch(p, url, sum string, download bool) error {
	if jbSum(p) == sum {
		return nil
	}
	if !download {
		return fmt.Errorf("jb: %s is missing or not the pinned file", p)
	}
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	fmt.Printf("step download %s\n", path.Base(url))
	client := &http.Client{Timeout: 10 * time.Minute}
	req, err := http.NewRequest("GET", url, nil)
	if err != nil {
		return err
	}
	req.Header.Set("User-Agent", "Carryseed packages")
	resp, err := client.Do(req)
	if err != nil {
		return fmt.Errorf("jb: download %s: %w", url, err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("jb: download %s: %s", url, resp.Status)
	}
	part := p + ".part"
	out, err := os.Create(part)
	if err != nil {
		return err
	}
	h := sha256.New()
	_, err = io.Copy(io.MultiWriter(out, h, &jbProgress{total: resp.ContentLength}), resp.Body)
	if cerr := out.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		os.Remove(part)
		return fmt.Errorf("jb: download %s: %w", url, err)
	}
	if got := hex.EncodeToString(h.Sum(nil)); got != sum {
		os.Remove(part)
		return fmt.Errorf("jb: %s has SHA-256 %s, not the pinned %s", url, got, sum)
	}
	return os.Rename(part, p)
}

type jbProgress struct {
	total, done, shown int64
}

func (w *jbProgress) Write(b []byte) (int, error) {
	w.done += int64(len(b))
	if w.done-w.shown >= 1<<20 || (w.total > 0 && w.done == w.total) {
		fmt.Printf("progress %d %d\n", w.done, w.total)
		w.shown = w.done
	}
	return len(b), nil
}

func jbSum(p string) string {
	f, err := os.Open(p)
	if err != nil {
		return ""
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return ""
	}
	return hex.EncodeToString(h.Sum(nil))
}

// jbUnpack puts the bootstrap and the package manager's package into jb, records the manager
// in dpkg's database, and adds what iDroid#2113's build-sileo.sh added: the default sources
// and the helpers' stand-ins. The package's maintainer script is not run: what Irisin's does
// (loading its daemon, registering its app) idroid-installd does at every start.
func jbUnpack(jb, bootstrap, managerDeb string) error {
	if err := os.MkdirAll(jb, 0o755); err != nil {
		return err
	}
	zr, wait, err := jbZstd(bootstrap)
	if err != nil {
		return err
	}
	if _, err := jbExtract(zr, jb, jbRel, "/var/jb/"); err != nil {
		zr.Close()
		wait()
		return fmt.Errorf("jb: bootstrap: %w", err)
	}
	zr.Close()
	if err := wait(); err != nil {
		return fmt.Errorf("jb: bootstrap: zstd: %w", err)
	}

	if _, err := jbInstallDeb(jb, managerDeb, jbRel, "/var/jb/"); err != nil {
		return err
	}
	if !jbHasApp(jb) {
		return errors.New("jb: the package manager's app is missing after unpacking")
	}

	sources := filepath.Join(jb, "etc/apt/sources.list.d")
	if err := os.MkdirAll(sources, 0o755); err != nil {
		return err
	}
	defaults := map[string]string{
		"procursus.sources": "Types: deb\nURIs: https://apt.procurs.us/\nSuites: 1900\nComponents: main\n",
		"sileo.sources": "Types: deb\nURIs: https://repo.chariz.com/\nSuites: ./\nComponents:\n\n" +
			"Types: deb\nURIs: https://havoc.app/\nSuites: ./\nComponents:\n",
	}
	for name, text := range defaults {
		p := filepath.Join(sources, name)
		if _, err := os.Lstat(p); os.IsNotExist(err) {
			if err := os.WriteFile(p, []byte(text), 0o644); err != nil {
				return err
			}
		}
	}

	// Stand-ins for the helpers until idroid-pkgclient replaces them (jbRefresh): restarting
	// SpringBoard or "rebooting" is ending the processes, since nothing else can restart them.
	kill := "#!/var/jb/bin/sh\nexport PATH=\"/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:$PATH\"\n" +
		"kill_proc() {\n  killall -9 \"$1\" 2>/dev/null || pkill -9 -x \"$1\" 2>/dev/null || true\n}\n"
	scripts := map[string]string{
		"usr/bin/sbreload":  kill + "kill_proc SpringBoard\nexit 0\n",
		"usr/bin/ldrestart": kill + "kill_proc Preferences\nkill_proc SpringBoard\nkill_proc Sileo\nexit 0\n",
		"sbin/reboot":       kill + "kill_proc Preferences\nkill_proc SpringBoard\nkill_proc Sileo\nexit 0\n",
		"usr/bin/launchctl": "#!/var/jb/bin/sh\ncase \"${1:-}\" in\n  reboot) exec /var/jb/usr/bin/ldrestart ;;\n" +
			"  kickstart|stop) printf '%s' \"$*\" | grep -qi SpringBoard && exec /var/jb/usr/bin/sbreload; exit 0 ;;\n" +
			"  *) exit 0 ;;\nesac\n",
	}
	for rel, text := range scripts {
		if err := os.MkdirAll(filepath.Dir(filepath.Join(jb, rel)), 0o755); err != nil {
			return err
		}
		if err := jbWriteAtomic(filepath.Join(jb, rel), []byte(text), 0o755); err != nil {
			return err
		}
	}
	return nil
}

// jbInstallDeb unpacks a package's data into jb (names mapped by rel; list paths start with
// prefix, where dpkg sees jb) and records it in jb's dpkg database as installed, the way dpkg
// -i would. It returns the unpacked paths.
func jbInstallDeb(jb, deb string, rel func(string) string, prefix string) ([]string, error) {
	control, data, err := jbDebMembers(deb)
	if err != nil {
		return nil, err
	}
	dr, err := jbDecompress(data.name, bytes.NewReader(data.body))
	if err != nil {
		return nil, err
	}
	list, err := jbExtract(dr, jb, rel, prefix)
	if err != nil {
		return nil, fmt.Errorf("jb: %s: %w", filepath.Base(deb), err)
	}
	cr, err := jbDecompress(control.name, bytes.NewReader(control.body))
	if err != nil {
		return nil, err
	}
	controlText, err := jbTarFile(cr, "control")
	if err != nil {
		return nil, fmt.Errorf("jb: %s's control: %w", filepath.Base(deb), err)
	}
	pkg := regexp.MustCompile(`(?m)^Package:\s*(\S+)`).FindStringSubmatch(controlText)
	if pkg == nil {
		return nil, fmt.Errorf("jb: %s names no package", filepath.Base(deb))
	}

	dpkg := filepath.Join(jb, "Library/dpkg")
	for _, d := range []string{"info", "updates", "triggers"} {
		if err := os.MkdirAll(filepath.Join(dpkg, d), 0o755); err != nil {
			return nil, err
		}
	}
	sorted := append([]string(nil), list...)
	sort.Strings(sorted)
	if err := os.WriteFile(filepath.Join(dpkg, "info", pkg[1]+".list"),
		[]byte(strings.Join(sorted, "\n")+"\n"), 0o644); err != nil {
		return nil, err
	}
	statusPath := filepath.Join(dpkg, "status")
	status, _ := os.ReadFile(statusPath)
	if !regexp.MustCompile(`(?m)^Package: ` + regexp.QuoteMeta(pkg[1]) + `$`).Match(status) {
		var stanza strings.Builder
		for _, line := range strings.Split(strings.TrimRight(controlText, "\n"), "\n") {
			stanza.WriteString(line + "\n")
			if strings.HasPrefix(line, "Package:") {
				stanza.WriteString("Status: install ok installed\n")
			}
		}
		status = append(jbEndStanza(status), []byte(stanza.String()+"\n")...)
		if err := jbWriteAtomic(statusPath, status, 0o644); err != nil {
			return nil, err
		}
	}
	return list, nil
}

func isDir(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.IsDir()
}

// jbZstd decompresses a .zst file with the image's zstd (a plain .tar is read as it is).
func jbZstd(p string) (io.ReadCloser, func() error, error) {
	if strings.HasSuffix(p, ".tar") {
		f, err := os.Open(p)
		return f, func() error { return nil }, err
	}
	cmd := exec.Command("zstd", "-dc", "--", p)
	cmd.Stderr = os.Stderr
	out, err := cmd.StdoutPipe()
	if err != nil {
		return nil, nil, err
	}
	if err := cmd.Start(); err != nil {
		return nil, nil, fmt.Errorf("jb: zstd: %w", err)
	}
	return out, cmd.Wait, nil
}

func jbDecompress(name string, r io.Reader) (io.Reader, error) {
	switch {
	case strings.HasSuffix(name, ".xz"):
		return xz.NewReader(bufio.NewReader(r))
	case strings.HasSuffix(name, ".gz"):
		return gzip.NewReader(r)
	case strings.HasSuffix(name, ".tar"):
		return r, nil
	}
	return nil, fmt.Errorf("jb: %s: compression not handled", name)
}

type jbMember struct {
	name string
	body []byte
}

// jbDebMembers reads a .deb's control and data archives (an ar archive).
func jbDebMembers(p string) (control, data jbMember, err error) {
	raw, err := os.ReadFile(p)
	if err != nil {
		return
	}
	if !bytes.HasPrefix(raw, []byte("!<arch>\n")) {
		err = fmt.Errorf("jb: %s is not a .deb", p)
		return
	}
	for off := 8; off+60 <= len(raw); {
		hdr := raw[off : off+60]
		name := strings.TrimRight(strings.TrimSpace(string(hdr[0:16])), "/")
		var size int
		if _, err = fmt.Sscanf(strings.TrimSpace(string(hdr[48:58])), "%d", &size); err != nil {
			return
		}
		off += 60
		if size < 0 || off+size > len(raw) {
			err = fmt.Errorf("jb: %s: a member runs past the end", p)
			return
		}
		m := jbMember{name, raw[off : off+size]}
		switch {
		case strings.HasPrefix(name, "control.tar"):
			control = m
		case strings.HasPrefix(name, "data.tar"):
			data = m
		}
		off += size + size%2
	}
	if control.name == "" || data.name == "" {
		err = fmt.Errorf("jb: %s has no control or data archive", p)
	}
	return
}

func jbTarFile(r io.Reader, want string) (string, error) {
	tr := tar.NewReader(r)
	for {
		h, err := tr.Next()
		if err != nil {
			return "", err
		}
		if strings.TrimPrefix(path.Clean(h.Name), "./") == want {
			b, err := io.ReadAll(tr)
			return string(b), err
		}
	}
}

// jbRel maps an archive's name to one under /var/jb: "" for an entry outside it (or jb itself).
func jbRel(name string) string {
	n := strings.TrimLeft(path.Clean("/"+name), "/")
	for _, prefix := range []string{"private/var/jb/", "var/jb/"} {
		if strings.HasPrefix(n, prefix) {
			return strings.TrimPrefix(n, prefix)
		}
	}
	return ""
}

// jbExtract unpacks an archive's entries into jb, each where rel maps its name ("" leaves it
// out). Owners are not kept: they are root's, or mobile's under var/mobile, as ikernel says by
// default. It returns the paths dpkg sees (prefix, then the mapped name), for dpkg's list.
func jbExtract(r io.Reader, jb string, mapName func(string) string, prefix string) ([]string, error) {
	tr := tar.NewReader(r)
	var list []string
	type dirMode struct {
		path  string
		perms uint32
	}
	var dirs []dirMode
	for {
		h, err := tr.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			return nil, err
		}
		rel := mapName(h.Name)
		if rel == "" || strings.Contains("/"+rel+"/", "/../") {
			continue
		}
		dst := filepath.Join(jb, filepath.FromSlash(rel))
		mode := os.FileMode(h.Mode & 0o777)
		perms := uint32(h.Mode & 0o7777)
		switch h.Typeflag {
		case tar.TypeDir:
			if err := os.MkdirAll(dst, 0o755); err != nil {
				return nil, err
			}
			dirs = append(dirs, dirMode{dst, perms})
			list = append(list, prefix+rel)
			continue
		case tar.TypeReg, tar.TypeRegA:
			if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
				return nil, err
			}
			if err := jbWriteFrom(dst, tr, mode|0o600); err != nil {
				return nil, err
			}
			if err := jbGuestMode(dst, perms, false); err != nil {
				return nil, err
			}
		case tar.TypeSymlink:
			if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
				return nil, err
			}
			os.RemoveAll(dst)
			if err := os.Symlink(h.Linkname, dst); err != nil {
				return nil, err
			}
		case tar.TypeLink:
			target := mapName(h.Linkname)
			if target == "" {
				continue
			}
			if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
				return nil, err
			}
			os.Remove(dst)
			src := filepath.Join(jb, filepath.FromSlash(target))
			if err := os.Link(src, dst); err != nil {
				f, oerr := os.Open(src)
				if oerr != nil {
					return nil, err
				}
				err = jbWriteFrom(dst, f, mode|0o600)
				f.Close()
				if err != nil {
					return nil, err
				}
			}
		default:
			continue
		}
		list = append(list, prefix+rel)
	}
	for i := len(dirs) - 1; i >= 0; i-- {
		if err := jbGuestMode(dirs[i].path, dirs[i].perms, true); err != nil {
			return nil, err
		}
	}
	return list, nil
}

// jbGuestMode gives a file the mode iOS sees, as ikernel's chmod does: the host's keeps the
// owner's access (the host process is no root), and a mode that differs from it, a setuid
// program's or a sticky directory's, goes into the xattr ikernel reads.
func jbGuestMode(p string, perms uint32, dir bool) error {
	host := perms&0o777 | 0o600
	if dir {
		host |= 0o700
	}
	if err := os.Chmod(p, os.FileMode(host)); err != nil {
		return err
	}
	if host == perms {
		jbRemoveModeAttr(p)
		return nil
	}
	return jbSetModeAttr(p, perms)
}

// jbRepairModes gives files unpacked before fwprep kept setuid, setgid and sticky bits
// (Carryseed 0.10.10 and earlier) the modes the bootstrap names, once: sudo, su, login and
// passwd setuid root, tmp sticky. A file whose mode was set since (dpkg, chmod) is left.
func jbRepairModes(jb, bootstrap string, rel func(string) string) {
	marker := filepath.Join(jb, ".carryseed-modes")
	if _, err := os.Lstat(marker); err == nil || !isFile(bootstrap) {
		return
	}
	zr, wait, err := jbZstd(bootstrap)
	if err != nil {
		return
	}
	tr := tar.NewReader(zr)
	ok := true
	for {
		h, err := tr.Next()
		if err != nil {
			ok = err == io.EOF
			break
		}
		r := rel(h.Name)
		if h.Mode&0o7000 == 0 || r == "" || strings.Contains("/"+r+"/", "/../") {
			continue
		}
		dir := h.Typeflag == tar.TypeDir
		if !dir && h.Typeflag != tar.TypeReg && h.Typeflag != tar.TypeRegA {
			continue
		}
		p := filepath.Join(jb, filepath.FromSlash(r))
		st, err := os.Lstat(p)
		if err != nil || st.IsDir() != dir || (!dir && !st.Mode().IsRegular()) || jbHasModeAttr(p) {
			continue
		}
		if err := jbGuestMode(p, uint32(h.Mode&0o7777), dir); err != nil {
			fmt.Printf("jb: mode of %s: %v\n", r, err)
		}
	}
	zr.Close()
	if werr := wait(); werr != nil || !ok {
		return
	}
	os.WriteFile(marker, nil, 0o644)
}

func jbWriteFrom(dst string, r io.Reader, mode os.FileMode) error {
	os.Remove(dst)
	f, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, mode)
	if err != nil {
		return err
	}
	if _, err := io.Copy(f, r); err != nil {
		f.Close()
		return err
	}
	if err := f.Chmod(mode); err != nil {
		f.Close()
		return err
	}
	return f.Close()
}

func jbWriteAtomic(p string, b []byte, mode os.FileMode) error {
	tmp := p + ".new"
	if err := os.WriteFile(tmp, b, mode); err != nil {
		return err
	}
	if err := os.Chmod(tmp, mode); err != nil {
		return err
	}
	if st, err := os.Lstat(p); err == nil && st.IsDir() {
		return fmt.Errorf("jb: %s is a directory", p)
	}
	return os.Rename(tmp, p)
}

// jbEndStanza makes sure dpkg's status ends with a blank line before another stanza.
func jbEndStanza(status []byte) []byte {
	if len(status) == 0 {
		return status
	}
	if !bytes.HasSuffix(status, []byte("\n")) {
		status = append(status, '\n')
	}
	if !bytes.HasSuffix(status, []byte("\n\n")) {
		status = append(status, '\n')
	}
	return status
}

// jbRefresh is what every boot with the packages on does (SileoBootstrap.refreshManagedRuntime):
// apt's and dpkg's directories, the virtual packages, the tweak directories, and the helpers
// Sileo runs, which become idroid-pkgclient (it asks idroid-installd's package service).
func jbRefresh(root, jb string) error {
	if !isDir(jb) {
		return nil
	}
	for _, rel := range []string{"var/lib/apt/lists/partial", "var/cache/apt/archives/partial", "var/log/apt",
		"Library/dpkg/info", "Library/dpkg/updates", "Library/dpkg/triggers"} {
		if err := os.MkdirAll(filepath.Join(jb, rel), 0o755); err != nil {
			return err
		}
	}
	for _, rel := range []string{"var/lib/apt", "var/lib/apt/lists", "var/lib/apt/lists/partial", "var/cache/apt",
		"var/cache/apt/archives", "var/cache/apt/archives/partial", "var/log/apt", "Library/dpkg",
		"Library/dpkg/info", "Library/dpkg/updates", "Library/dpkg/triggers"} {
		os.Chmod(filepath.Join(jb, rel), 0o755)
	}
	for _, rel := range []string{"var/lib/apt/sileolists/partial", "tmp"} {
		if err := os.MkdirAll(filepath.Join(jb, rel), 0o777); err != nil {
			return err
		}
	}
	for _, rel := range []string{"var/lib/apt/sileolists", "var/lib/apt/sileolists/partial"} {
		os.Chmod(filepath.Join(jb, rel), 0o777)
	}
	jbGuestMode(filepath.Join(jb, "tmp"), 0o1777, true)
	marker := filepath.Join(jb, ".installed_dopamine")
	if _, err := os.Lstat(marker); os.IsNotExist(err) {
		if err := os.WriteFile(marker, nil, 0o644); err != nil {
			return err
		}
	}
	if err := jbVirtualPackages(root, filepath.Join(jb, "Library/dpkg/status"), "iphoneos-arm64"); err != nil {
		return err
	}
	if err := jbIrisinTrigger(jb, true); err != nil {
		return err
	}
	if err := jbTweakLayout(jb); err != nil {
		return err
	}

	if err := jbZshenv(jb); err != nil {
		return err
	}

	usrBin, sbin := filepath.Join(jb, "usr/bin"), filepath.Join(jb, "sbin")
	for _, d := range []string{usrBin, sbin} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			return err
		}
	}
	// It waits until the installer has registered the apps (idroid-installd.m says why).
	uicache := "#!/var/jb/bin/sh\n" +
		"d=/private/var/mobile/Media/iDroidInbox\n" +
		"[ -p $d/.wake ] || exit 0\n" +
		"r=$d/.uicache-$$\n" +
		": > $r 2>/dev/null || r=\n" +
		"printf '1' > $d/.wake 2>/dev/null || true\n" +
		"n=0\n" +
		"while [ -n \"$r\" ] && [ -e $r ] && [ $n -lt 600 ]; do /var/jb/usr/bin/sleep 0.2; n=$((n+1)); done\n" +
		"[ -z \"$r\" ] || /var/jb/usr/bin/rm -f $r\n" +
		"exit 0\n"
	wrappers := map[string][]byte{filepath.Join(usrBin, "uicache"): []byte(uicache)}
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
	// Tweaks resolve bootstrap paths through this. A packaged libroot would ask jailbreakd,
	// which is not here, so the diversion keeps this copy.
	if libroot, err := os.ReadFile(filepath.Join(root, "usr/libexec/libroot.dylib")); err == nil {
		dest := filepath.Join(jb, "usr/lib/libroot.dylib")
		if err := os.MkdirAll(filepath.Dir(dest), 0o755); err != nil {
			return err
		}
		wrappers[dest] = libroot
	}
	if err := jbDivert(jb, wrappers); err != nil {
		return err
	}
	for t, b := range wrappers {
		if err := jbWrapper(t, b); err != nil {
			return err
		}
	}
	// Maintainer scripts name /bin/sh, which iOS does not have.
	if _, err := os.Lstat(filepath.Join(jb, "bin/sh")); err == nil {
		binSh := filepath.Join(root, "bin/sh")
		if _, err := os.Lstat(binSh); os.IsNotExist(err) {
			if err := os.MkdirAll(filepath.Dir(binSh), 0o755); err != nil {
				return err
			}
			if err := os.Symlink("/var/jb/bin/sh", binSh); err != nil {
				return err
			}
		}
	}
	return nil
}

// jbIrisinTrigger asks dpkg to refresh the registered apps when Irisin replaces
// its daemon during a self-update. The installer then copies the new app before
// the old instance asks irisind to register itself. A separate virtual package
// leaves the bootstrap's launchctl maintainer scripts and other triggers alone.
func jbIrisinTrigger(jb string, rootless bool) error {
	dpkg := filepath.Join(jb, "Library/dpkg")
	statusPath := filepath.Join(dpkg, "status")
	status, err := os.ReadFile(statusPath)
	if err != nil {
		return err
	}
	installed := false
	for _, stanza := range strings.Split(string(status), "\n\n") {
		if strings.HasPrefix(stanza, "Package: wiki.qaq.irisin\n") &&
			strings.Contains(stanza+"\n", "\nStatus: install ok installed\n") {
			installed = true
			break
		}
	}
	if !installed {
		return nil
	}
	const pkg = "carryseed-irisin-refresh"
	if !bytes.Contains(append([]byte{'\n'}, status...), []byte("\nPackage: "+pkg+"\n")) {
		status = jbEndStanza(status)
		status = append(status, []byte("Package: "+pkg+"\nStatus: install ok installed\nPriority: optional\nSection: System\nMaintainer: Carryseed\nArchitecture: all\nVersion: 1.0\nDescription: Refresh Irisin registration after an update\n")...)
		if err := jbWriteAtomic(statusPath, status, 0o644); err != nil {
			return err
		}
	}
	info := filepath.Join(dpkg, "info")
	if err := os.MkdirAll(info, 0o755); err != nil {
		return err
	}
	if err := jbWriteAtomic(filepath.Join(info, pkg+".list"), nil, 0o644); err != nil {
		return err
	}
	daemon, shell, uicache := "/usr/libexec/irisind", "/bin/sh", "/usr/bin/uicache"
	if rootless {
		daemon, shell, uicache = "/var/jb"+daemon, "/var/jb/bin/sh", "/var/jb/usr/bin/uicache"
	}
	if err := jbWriteAtomic(filepath.Join(info, pkg+".triggers"), []byte("interest-noawait "+daemon+"\n"), 0o644); err != nil {
		return err
	}
	postinst := "#!" + shell + "\n[ \"$1\" = triggered ] && " + uicache + " -a\nexit 0\n"
	if err := jbWriteAtomic(filepath.Join(info, pkg+".postinst"), []byte(postinst), 0o755); err != nil {
		return err
	}
	file := filepath.Join(dpkg, "triggers/File")
	entries, err := os.ReadFile(file)
	if err != nil && !os.IsNotExist(err) {
		return err
	}
	line := daemon + " " + pkg + "/noawait"
	for _, existing := range strings.Split(string(entries), "\n") {
		if existing == line {
			return nil
		}
	}
	if len(entries) > 0 && entries[len(entries)-1] != '\n' {
		entries = append(entries, '\n')
	}
	entries = append(entries, []byte(line+"\n")...)
	return jbWriteAtomic(file, entries, 0o644)
}

// Apps start with iOS's own PATH, which has no /var/jb, and a terminal (NewTerm's login -p)
// keeps it. zsh reads /var/jb/etc/zprofile, which adds the rootless directories, only after
// its first-run setup, which then finds no rm. zshenv comes first. No package ships one; a
// user's own is left alone.
const jbZshenvText = `# Carryseed: apps start with iOS's PATH, which has no /var/jb (zprofile adds it, later).
case ":$PATH:" in
  *:/var/jb/usr/bin:*) ;;
  *) export PATH="/var/jb/usr/local/bin:/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:$PATH" ;;
esac
`

func jbZshenv(jb string) error {
	p := filepath.Join(jb, "etc/zshenv")
	if !isDir(filepath.Dir(p)) {
		return nil
	}
	if _, err := os.Lstat(p); !os.IsNotExist(err) {
		return err
	}
	return jbWriteAtomic(p, []byte(jbZshenvText), 0o644)
}

// jbDivert registers a local dpkg diversion for each stand-in, so a package that ships the
// file (uikittools' uicache, Sileo's giveMeRoot on a Sileo update) installs its copy beside
// it as PATH.distrib instead of over it. A packaged copy already in place moves there, as
// dpkg-divert --rename would.
func jbDivert(jb string, wrappers map[string][]byte) error {
	return jbDivertAs(jb, "/var/jb/", wrappers)
}

// jbDivertAs is jbDivert for a dpkg that sees jb as prefix ("/var/jb/", or "/" in a jbroot).
func jbDivertAs(jb, prefix string, wrappers map[string][]byte) error {
	dbPath := filepath.Join(jb, "Library/dpkg/diversions")
	if !isDir(filepath.Dir(dbPath)) {
		return nil
	}
	db, err := os.ReadFile(dbPath)
	if err != nil && !os.IsNotExist(err) {
		return err
	}
	have := map[string]bool{}
	lines := strings.Split(strings.TrimSuffix(string(db), "\n"), "\n")
	for i := 0; i+2 < len(lines); i += 3 {
		have[lines[i]] = true
	}
	paths := make([]string, 0, len(wrappers))
	for p := range wrappers {
		paths = append(paths, p)
	}
	sort.Strings(paths)
	out := db
	if len(out) > 0 && out[len(out)-1] != '\n' {
		out = append(out, '\n')
	}
	for _, p := range paths {
		if !isDir(filepath.Dir(p)) {
			continue
		}
		rel, err := filepath.Rel(jb, p)
		if err != nil {
			return err
		}
		from := prefix + filepath.ToSlash(rel)
		if have[from] {
			continue
		}
		if cur, err := os.ReadFile(p); err == nil && !bytes.Equal(cur, wrappers[p]) && !isFile(p+".distrib") {
			if err := os.Rename(p, p+".distrib"); err != nil {
				return err
			}
		}
		out = append(out, from+"\n"+from+".distrib\n:\n"...)
	}
	if bytes.Equal(out, db) {
		return nil
	}
	return jbWriteAtomic(dbPath, out, 0o644)
}

func jbWrapper(p string, b []byte) error {
	if !isDir(filepath.Dir(p)) {
		return nil
	}
	if st, err := os.Lstat(p); err == nil && st.Mode().IsRegular() {
		if cur, err := os.ReadFile(p); err == nil && bytes.Equal(cur, b) {
			return os.Chmod(p, 0o755)
		}
	}
	tmp := p + ".new"
	if err := os.WriteFile(tmp, b, 0o755); err != nil {
		return err
	}
	if err := os.Chmod(tmp, 0o755); err != nil {
		return err
	}
	os.Remove(p)
	return os.Rename(tmp, p)
}

var jbLaunchctlVersion = regexp.MustCompile(`(?m)(^Package: launchctl\n(?:[^\n]+\n)*?^Version: )[^\n]+`)

// Each installation advertises its own version to dpkg. A legacy root
// without SystemVersion.plist keeps the original firmware default.
func jbVirtualPackages(root, statusPath, arch string) error {
	raw, err := os.ReadFile(statusPath)
	if os.IsNotExist(err) {
		return nil
	} else if err != nil {
		return err
	}
	lines := strings.Split(string(raw), "\n")
	var b strings.Builder
	prev := ""
	for i, line := range lines {
		if i > 0 && strings.HasPrefix(line, "Package: ") && prev != "" {
			b.WriteString("\n")
		}
		if i > 0 {
			b.WriteString("\n")
		}
		b.WriteString(line)
		prev = line
	}
	txt := b.String()
	version := installedOS(root).ProductVersion
	if version == "" {
		version = "27.2.1"
	}
	jbVirtual := [][3]string{
		{"firmware", version, "Virtual iOS firmware version package"},
		{"cy+os.ios", version, "Virtual iOS operating system package"},
		{"cy+cpu.arm64", "0", "Virtual arm64 CPU architecture package"},
		{"org.swift.libswift", "5.0", "Virtual Swift runtime package"},
		{"libkrw0-plugin", "1.0", "Virtual libkrw plugin placeholder"},
	}

	var add strings.Builder
	for _, p := range jbVirtual {
		header := "Package: " + p[0] + "\n"
		if !strings.HasPrefix(txt, header) && !strings.Contains(txt, "\n"+header) {
			fmt.Fprintf(&add, "\nPackage: %s\nStatus: install ok installed\nPriority: required\nSection: System\n"+
				"Maintainer: Carryseed\nArchitecture: %s\nVersion: %s\nDescription: %s\n", p[0], arch, p[1], p[2])
		}
	}
	// dpkg warns about a package with no list of files: these have none.
	info := filepath.Join(filepath.Dir(statusPath), "info")
	if isDir(info) {
		for _, p := range jbVirtual {
			list := filepath.Join(info, p[0]+".list")
			if _, err := os.Lstat(list); os.IsNotExist(err) {
				if err := os.WriteFile(list, nil, 0o644); err != nil {
					return err
				}
			}
		}
	}
	updated := strings.Replace(txt, "Package: launchctl\nStatus: install ok installed\n",
		"Package: launchctl\nStatus: hold ok installed\n", 1)
	updated = jbLaunchctlVersion.ReplaceAllString(updated, "${1}99:1.2.0-idroid")
	if add.Len() > 0 {
		if updated != "" && !strings.HasSuffix(updated, "\n") {
			updated += "\n"
		}
		updated += add.String()
	}
	updated = jbAllowIrisinManager(updated)
	if updated == string(raw) {
		return nil
	}
	return jbWriteAtomic(statusPath, []byte(updated), 0o644)
}

// Procursus's essential package accepts Sileo, Zebra, Cydia or OpenSSH as its package manager,
// but not Irisin. Irisin's dependency resolver then refuses every update, including its own.
// Add the installed Irisin as another choice in that existing alternatives group. Keep the
// bootstrap's other dependencies and leave devices using another manager alone.
func jbAllowIrisinManager(status string) string {
	stanzas := strings.Split(status, "\n\n")
	haveIrisin := false
	for _, stanza := range stanzas {
		if strings.HasPrefix(stanza, "Package: wiki.qaq.irisin\n") &&
			strings.Contains(stanza+"\n", "\nStatus: install ok installed\n") {
			haveIrisin = true
			break
		}
	}
	if !haveIrisin {
		return status
	}
	for i, stanza := range stanzas {
		if !strings.HasPrefix(stanza, "Package: essential\n") ||
			!strings.Contains(stanza+"\n", "\nStatus: install ok installed\n") {
			continue
		}
		lines := strings.Split(stanza, "\n")
		for j, line := range lines {
			if strings.HasPrefix(line, "Depends: ") && !strings.Contains(line, "wiki.qaq.irisin") {
				lines[j] = strings.Replace(line, " | openssh-server", " | openssh-server | wiki.qaq.irisin", 1)
			}
		}
		stanzas[i] = strings.Join(lines, "\n")
	}
	return strings.Join(stanzas, "\n\n")
}

// jbTweakLayout makes usr/lib/TweakInject the directory and Library/MobileSubstrate/
// DynamicLibraries a link to it, as ElleKit expects; safe to do again after an interruption.
func jbTweakLayout(jb string) error {
	ti := filepath.Join(jb, "usr/lib/TweakInject")
	dyn := filepath.Join(jb, "Library/MobileSubstrate/DynamicLibraries")
	if st, err := os.Lstat(ti); err == nil && st.Mode()&os.ModeSymlink != 0 {
		target, _ := os.Readlink(ti)
		if !strings.Contains(target, "DynamicLibraries") {
			return nil
		}
		if err := os.Remove(ti); err != nil {
			return err
		}
	}
	st, err := os.Lstat(dyn)
	if err != nil || st.Mode()&os.ModeSymlink != 0 || !st.IsDir() {
		return nil
	}
	if err := os.MkdirAll(ti, 0o755); err != nil {
		return err
	}
	entries, err := os.ReadDir(dyn)
	if err != nil {
		return err
	}
	for _, e := range entries {
		dst := filepath.Join(ti, e.Name())
		os.RemoveAll(dst)
		if err := os.Rename(filepath.Join(dyn, e.Name()), dst); err != nil {
			return err
		}
	}
	if err := os.Remove(dyn); err != nil {
		return err
	}
	return os.Symlink("/var/jb/usr/lib/TweakInject", dyn)
}
