// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"time"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"github.com/blacktop/go-plist"
)

// Where the device tree is in an IPSW; the download keeps the base name.
const deviceTreeDir = "Firmware/all_flash/"

// A device's firmware: its IPSW and the members of it install reads, with their sizes
// unpacked. A watch has no OS cryptex: its shared cache is on the System volume.
type firmwareSet struct {
	ipswSize        int64
	systemImage     string
	systemSize      uint64
	cryptexImage    string // "" when the firmware has none
	cryptexSize     uint64
	appCryptexImage string // "" when the firmware has none (macOS Safari App cryptex)
	appCryptexSize  uint64
	deviceTree      string
	deviceTreeSize  uint64
	exclave         ipswMember // Ap,ExclaveOS in the IPSW BuildManifest, when present
	ota             string     // an OTA update in place of the IPSW (ota.go): its file's name
	otaSize         int64
}

const (
	phoneDevice = "iPhone14,7"
	duoDevice   = "iPhone19,4"
	macDevice   = "MacBookAir10,1"
)

// The firmwares install knows, by device: the table's models (devices.json, which
// docker/fetch-firmware.py downloads the same members from), and the Mac, which is fwprep's
// alone (Carryseed offers no macOS device).
var firmwares = func() map[string]firmwareSet {
	// MacBook Air (M1): macOS 27.2.1 (26B131).
	all := map[string]firmwareSet{
		macDevice: {25595954706, "141-12228-174.dmg.aea", 11274289152, "141-12293-176.dmg.aea", 2415919104, "141-12233-179.dmg", 54525952, "DeviceTree.j313ap.im4p", 43208, ipswMember{}, "", 0},
	}
	for id, m := range modelsByID {
		all[id] = m.firmware()
	}
	return all
}()

// members are what install reads of the firmware's IPSW, the device tree first; the
// large AEA images are read in place, so they must be stored, not compressed.
func (f firmwareSet) members() []ipswMember {
	if f.ota != "" {
		return nil // not an IPSW: the OTA is downloaded whole
	}
	m := []ipswMember{{deviceTreeDir + f.deviceTree, f.deviceTreeSize, false}}
	if f.exclave.name != "" {
		m = append(m, f.exclave)
	}
	if f.appCryptexImage != "" {
		m = append(m, ipswMember{f.appCryptexImage, f.appCryptexSize, false})
	}
	if f.cryptexImage != "" {
		m = append(m, ipswMember{f.cryptexImage, f.cryptexSize, strings.HasSuffix(f.cryptexImage, ".aea")})
	}
	return append(m, ipswMember{f.systemImage, f.systemSize, true})
}

const (
	iosCacheDir = "System/Library/Caches/com.apple.dyld"
	macCacheDir = "System/Library/dyld"
)

// Only filter the volume that holds the cache. On the phone, writing the symbols
// just to remove them in prepareCache would cost another 1.25 GB.
func installEntries(system bool, cacheDir string) entryFilter {
	return func(dir string, entries []apfs.Entry) []apfs.Entry {
		if system && dir == "" {
			// The APFS driver's placeholder does not belong in the root.
			return slices.DeleteFunc(entries, func(e apfs.Entry) bool { return e.Name == ".file" })
		}
		if cacheDir == "" || dir != cacheDir {
			return entries
		}
		entries = slices.DeleteFunc(entries, func(e apfs.Entry) bool {
			return e.Type == uint16(types.DT_REG) && discardCacheFile(e.Name)
		})
		// The largest subcache sorts last by name. Start it alongside the others.
		for i, e := range entries {
			if strings.HasSuffix(e.Name, ".dyldlinkedit") {
				entries[0], entries[i] = entries[i], entries[0]
				break
			}
		}
		return entries
	}
}

// Rebase and rewrite each subcache while its pages are still hot. Waiting for the
// entire volume to be written can cost a second read of several GB on a phone.
func installOptions(dest string, system bool, cacheDir string) extractOptions {
	opts := extractOptions{filter: installEntries(system, cacheDir)}
	if cacheDir != "" {
		prefix := filepath.Join(dest, cacheDir) + "/"
		host := HostOptions()
		opts.afterWrite = func(path string) error {
			if name, ok := strings.CutPrefix(path, prefix); ok && cacheFileName.MatchString(name) {
				return prepareCacheFile(path, host, false)
			}
			return nil
		}
	}
	return opts
}

// install makes a root ikernel boots out of the downloaded members, in `root`, which must
// not exist yet or be what an interrupted install left (it is started over).
func install(args []string) error {
	fl := flag.NewFlagSet("install", flag.ExitOnError)
	firmware := fl.String("firmware", "", "directory of the downloaded members")
	root := fl.String("root", "", "the root to make")
	ikernel := fl.String("ikernel", "", "ikernel, which runs the firmware's newfs_apfs for the disk")
	local := fl.Bool("local-ipsw", false, "read a seekable IPSW (an Apple TV's: its OTA update) on stdin or a passed descriptor")
	localBytes := fl.Int64("local-size", 0, "the size of the file on stdin, where that is a disk of whole sectors")
	socket := fl.String("local-ipsw-socket", "", "private Unix socket for IPSW descriptor")
	exclaveOnly := fl.Bool("exclave-only", false, "add the ExclaveOS cryptex to an existing root")
	appOnly := fl.Bool("app-cryptex-only", false, "add the App cryptex to an existing root")
	keep := fl.Bool("keep", false, "keep the images afterwards")
	device := fl.String("device", phoneDevice, "the device the firmware is for")
	fl.Parse(args)
	if *firmware == "" || *root == "" || (!*exclaveOnly && !*appOnly && *ikernel == "") {
		usage()
	}
	fw, ok := firmwares[*device]
	if !ok {
		return fmt.Errorf("no firmware known for %s", *device)
	}
	img := func(name string) string { return filepath.Join(*firmware, name) }
	open := func(name string) (*image, error) { return openImage(img(name)) }
	// Where the registry step reads the device tree, which an OTA update is unpacked with.
	treePath := img(fw.deviceTree)
	if *local {
		if err := os.MkdirAll(*firmware, 0700); err != nil {
			return err
		}
		source := os.Stdin
		if *socket != "" {
			var err error
			source, err = receiveFirmwareFD(*socket)
			if err != nil {
				return err
			}
			defer source.Close()
		}
		treePath += ".local"
		defer os.Remove(treePath)
		var err error
		if fw.ota != "" {
			var size int64
			if size, err = localSize(source, *localBytes, fw.otaSize); err != nil {
				return err
			}
			open = func(name string) (*image, error) { return openImageSource(img(name), source, size) }
		} else if open, err = openLocal(source, *localBytes, fw, img, treePath); err != nil {
			return err
		}
	}
	if *appOnly {
		if fw.appCryptexImage == "" || *device == macDevice {
			return fmt.Errorf("no App cryptex to add for %s", *device)
		}
		if err := installAppCryptex(*root, fw.appCryptexImage, open); err != nil {
			return err
		}
		if !*keep && !*local {
			os.Remove(img(fw.appCryptexImage))
		}
		return nil
	}
	if *exclaveOnly {
		if fw.exclave.name == "" {
			return fmt.Errorf("no ExclaveOS image for %s", *device)
		}
		if err := installExclave(*root, fw.exclave.name, open); err != nil {
			return err
		}
		if !*keep && !*local {
			os.Remove(img(fw.exclave.name))
			os.Remove(img(fw.exclave.name) + ".key")
		}
		return nil
	}
	if err := os.RemoveAll(*root); err != nil {
		return err
	}

	// CI and the app's fwprep.log both capture stderr. Keep the progress
	// protocol on stdout independent of the timings.
	var current string
	var started time.Time
	step := func(name string) {
		if current != "" {
			fmt.Fprintf(os.Stderr, "fwprep: %s took %s\n", current, time.Since(started).Round(time.Millisecond))
		}
		current, started = name, time.Now()
		fmt.Println("step", name)
	}

	// The System volume, with what restore leaves of the Data volume under private/var.
	step("system")
	systemCache := ""
	if fw.cryptexImage == "" {
		systemCache = iosCacheDir
	}
	var im *image
	var err error
	if fw.ota != "" {
		im, err = open(fw.ota)
		if err != nil {
			return err
		}
		err = extractOTA(im, fw.deviceTree, treePath, *root, otaInstallOptions(*root), progressBytes)
		im.Close()
	} else {
		im, err = open(fw.systemImage)
		if err != nil {
			return err
		}
		err = extract(im, "", *root, installOptions(*root, true, systemCache), progressBytes)
		im.Close()
	}
	if err != nil {
		return fmt.Errorf("system volume: %w", err)
	}

	// The OS cryptex, where the System volume's System/Cryptexes/OS points, and the shared
	// cache in it; without one the cache is on the System volume.
	cacheDir := filepath.Join(*root, systemCache)
	if fw.cryptexImage != "" {
		step("cryptex")
		im, err = open(fw.cryptexImage)
		if err != nil {
			return err
		}
		cryptexRoot := filepath.Join(*root, "private/preboot/Cryptexes/OS")
		cryptexCache := iosCacheDir
		if *device == macDevice {
			cryptexRoot = filepath.Join(*root, "System/Volumes/Preboot/Cryptexes/OS")
			cryptexCache = macCacheDir
		}
		err = extract(im, "", cryptexRoot, installOptions(cryptexRoot, false, cryptexCache), progressBytes)
		im.Close()
		if err != nil {
			return fmt.Errorf("OS cryptex: %w", err)
		}
		cacheDir = filepath.Join(cryptexRoot, cryptexCache)
		if *device == macDevice {
			linkDir := filepath.Join(*root, "System/Cryptexes")
			if err := os.MkdirAll(linkDir, 0o755); err != nil {
				return err
			}
			link := filepath.Join(linkDir, "OS")
			if _, lerr := os.Lstat(link); os.IsNotExist(lerr) {
				if err := os.Symlink("../Volumes/Preboot/Cryptexes/OS", link); err != nil {
					return err
				}
			}
		}
		if fw.appCryptexImage != "" && *device != macDevice {
			if err := installAppCryptex(*root, fw.appCryptexImage, open); err != nil {
				return err
			}
		} else if fw.appCryptexImage != "" {
			im, err = open(fw.appCryptexImage)
			if err != nil {
				return err
			}
			appCryptexRoot := filepath.Join(*root, "System/Volumes/Preboot/Cryptexes/App")
			err = extract(im, "", appCryptexRoot, extractOptions{}, progressBytes)
			im.Close()
			if err != nil {
				return fmt.Errorf("App cryptex: %w", err)
			}
			if *device == macDevice {
				linkDir := filepath.Join(*root, "System/Cryptexes")
				if err := os.MkdirAll(linkDir, 0o755); err != nil {
					return err
				}
				link := filepath.Join(linkDir, "App")
				if _, lerr := os.Lstat(link); os.IsNotExist(lerr) {
					if err := os.Symlink("../Volumes/Preboot/Cryptexes/App", link); err != nil {
						return err
					}
				}
			}
		}
	}

	if fw.exclave.name != "" {
		step("exclave")
		if err := installExclave(*root, fw.exclave.name, open); err != nil {
			return err
		}
	}

	step("cache")
	if err := patchCache(cacheDir); err != nil {
		return fmt.Errorf("shared cache: %w", err)
	}

	step("registry")
	if err := installRegistry(*root, treePath); err != nil {
		return fmt.Errorf("registry: %w", err)
	}

	step("data")
	if *device == macDevice {
		if err := prepareMacOSData(*root); err != nil {
			return fmt.Errorf("macOS data volume: %w", err)
		}
	} else {
		if err := prepareData(*root, *ikernel, false); err != nil {
			return fmt.Errorf("data volume: %w", err)
		}
	}

	// What scripts/demo.sh marks a root it installed with.
	for _, f := range []string{".system-volume", "private/var/.data-volume"} {
		if err := os.WriteFile(filepath.Join(*root, f), nil, 0o644); err != nil {
			return err
		}
	}
	if !*keep && !*local {
		for _, name := range []string{fw.systemImage, fw.cryptexImage, fw.appCryptexImage, fw.exclave.name, fw.ota} {
			if name == "" {
				continue
			}
			os.Remove(img(name))
			os.Remove(img(name) + ".key")
		}
	}
	step("done")
	return nil
}

// openLocal reads the members of an IPSW in place, less the tiny device tree, which it writes to
// treePath: the large AEA members are never copied.
func openLocal(source *os.File, given int64, fw firmwareSet, img func(string) string, treePath string) (func(string) (*image, error), error) {
	archive, err := openLocalIPSW(source, given, fw)
	if err != nil {
		return nil, err
	}
	tree, err := archive.tree()
	if err != nil {
		return nil, err
	}
	if err := os.WriteFile(treePath, tree, 0600); err != nil {
		return nil, err
	}
	return func(name string) (*image, error) {
		if !archive.isStored(name) {
			tmp := img(name) + ".local"
			if err := archive.extractFile(name, tmp); err != nil {
				return nil, err
			}
			im, err := openImage(tmp)
			os.Remove(tmp)
			return im, err
		}
		r, size, err := archive.section(name)
		if err != nil {
			return nil, err
		}
		return openImageSource(img(name), r, size)
	}, nil
}

// The App cryptex has Safari's settings and its daemons: the System volume's links to them
// (System/Library/PreferenceBundles/MobileSafariSettings.bundle) lead there through
// System/Cryptexes/App, and without it that page is blank.
func installAppCryptex(root, name string, open func(string) (*image, error)) error {
	return stageCryptex(root, "App", "System/Library/PreferenceBundles/MobileSafariSettings.bundle", func(stage string) error {
		im, err := open(name)
		if err != nil {
			return err
		}
		defer im.Close()
		return extract(im, "", stage, extractOptions{}, nil)
	})
}

// SILManager builds its indicator manifest from the ExclaveOS cryptex. Publish
// the volume only after extraction finishes so an interrupted upgrade can retry.
func installExclave(root, name string, open func(string) (*image, error)) error {
	return stageExclave(root, func(stage string) error {
		im, err := open(name)
		if err != nil {
			return err
		}
		defer im.Close()
		return extract(im, "", stage, extractOptions{}, progressBytes)
	})
}

func stageExclave(root string, unpack func(string) error) error {
	return stageCryptex(root, "ExclaveOS", "System/ExclaveKit", unpack)
}

// stageCryptex unpacks a cryptex beside its place and moves it there whole, unless the
// directory `has`, which it must have, is there already.
func stageCryptex(root, name, has string, unpack func(string) error) error {
	dest := filepath.Join(root, "private/preboot/Cryptexes", name)
	if info, err := os.Stat(filepath.Join(dest, has)); err == nil && info.IsDir() {
		return nil
	} else if err != nil && !os.IsNotExist(err) {
		return err
	}
	parent := filepath.Dir(dest)
	if err := os.MkdirAll(parent, 0755); err != nil {
		return err
	}
	tmp, err := os.MkdirTemp(parent, ".cryptex-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(tmp)
	stage := filepath.Join(tmp, name)
	if err := unpack(stage); err != nil {
		return fmt.Errorf("%s cryptex: %w", name, err)
	}
	if info, err := os.Stat(filepath.Join(stage, has)); err != nil || !info.IsDir() {
		return fmt.Errorf("the %s cryptex's image is missing %s", name, has)
	}
	// Unlike os.Rename, rename(2) accepts an empty mount point but still
	// refuses to replace a populated directory.
	return syscall.Rename(stage, dest)
}

func progressBytes(files, bytes int64) { fmt.Printf("progress %d %d\n", bytes, files) }

func writePlist(path string, v any) error {
	b, err := plist.Marshal(v, plist.BinaryFormat)
	if err != nil {
		return err
	}
	return os.WriteFile(path, b, 0o644)
}

func lastLines(b []byte, n int) string {
	lines := bytes.Split(bytes.TrimSpace(b), []byte("\n"))
	if len(lines) > n {
		lines = lines[len(lines)-n:]
	}
	return string(bytes.Join(lines, []byte("\n")))
}
