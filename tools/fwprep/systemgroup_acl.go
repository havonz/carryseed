// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

// On old disks containermanagerd has already provisioned these directories,
// but the kernel discarded the ACLs. Reproduce the class-13 template observed
// on freshly provisioned 23G90 and 24B156 system groups. Never change a
// container's metadata, mode, data files, or an existing ACL.
func restoreSystemGroupACLs(root string) error {
	if runtime.GOOS != "linux" && runtime.GOOS != "android" {
		return nil
	}
	const path = "private/var/containers/Shared/SystemGroup"
	const attr = "user.idroid.acl"
	stamp := filepath.Join(root, registryDir, "systemgroup-acl.version")
	if b, err := os.ReadFile(stamp); err == nil && string(b) == "1\n" {
		return nil
	}
	r, err := os.OpenRoot(root)
	if err != nil {
		return err
	}
	defer r.Close()
	groups, err := fs.ReadDir(r.FS(), path)
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	db, err := r.ReadFile("private/etc/group")
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var gid uint64
	for _, line := range strings.Split(string(db), "\n") {
		fields := strings.SplitN(line, ":", 4)
		if len(fields) == 4 && fields[0] == "systemusers" {
			gid, err = strconv.ParseUint(fields[2], 10, 32)
			if err != nil {
				return err
			}
			break
		}
	}
	if gid == 0 {
		return nil
	}
	// Same native filesec layout as kernel/acl.h. The first entry propagates
	// to descendants. Only the narrower second entry applies at the root.
	makeACL := func(inherited bool) []byte {
		b := make([]byte, 44)
		binary.LittleEndian.PutUint32(b, 0x012cc16d)
		add := func(flags, rights uint32) {
			b = append(b, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef)
			b = binary.BigEndian.AppendUint32(b, uint32(gid))
			b = binary.LittleEndian.AppendUint32(b, flags)
			b = binary.LittleEndian.AppendUint32(b, rights)
		}
		if inherited {
			add(0x71, 0x3ffe)
		} else {
			add(0x161, 0x3ffe)
			add(0x1, 0x624)
		}
		binary.LittleEndian.PutUint32(b[36:], uint32((len(b)-44)/24))
		return b
	}
	parent, child := makeACL(false), makeACL(true)
	for _, entry := range groups {
		if !entry.IsDir() || !strings.HasPrefix(entry.Name(), "systemgroup.") {
			continue
		}
		group, err := r.OpenRoot(path + "/" + entry.Name())
		if err != nil {
			return err
		}
		err = restoreGroupDirectories(group, entry.Name(), attr, parent, child)
		group.Close()
		if err != nil {
			return fmt.Errorf("restore ACLs for %s: %w", entry.Name(), err)
		}
	}
	if !isDir(filepath.Dir(stamp)) {
		return nil
	}
	return writeFileAtomic(stamp, []byte("1\n"))
}

func restoreGroupDirectories(group *os.Root, name, attr string, parent, child []byte) error {
	info, err := group.Lstat(mcmMetadataFile)
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() {
		return nil
	}
	raw, err := group.ReadFile(mcmMetadataFile)
	if err != nil {
		return err
	}
	var meta struct {
		MCMMetadataIdentifier    string
		MCMMetadataContentClass  uint64
		MCMMetadataSchemaVersion uint64
		MCMMetadataOwnership     map[string]any
	}
	if _, err = plist.Unmarshal(raw, &meta); err != nil || meta.MCMMetadataContentClass != 13 ||
		meta.MCMMetadataSchemaVersion != 2 || meta.MCMMetadataIdentifier != name {
		return nil
	}
	if o := meta.MCMMetadataOwnership; o != nil {
		uid, hasUID := plistInt(o["uid"])
		gid, hasGID := plistInt(o["gid"])
		version, _ := plistInt(o["version"])
		if !hasUID || !hasGID || uid != 0 || gid != 0 || version != 1 || o["mode"] != "u+rwx,g+rx,o+rx" {
			return nil
		}
	}
	root, err := group.Open(".")
	if err != nil {
		return err
	}
	defer root.Close()
	if _, err = unix.Fgetxattr(int(root.Fd()), attr, nil); err == nil {
		return nil
	} else if !errors.Is(err, unix.ENODATA) {
		return err
	}
	// The ACL-less nobody:nobody 000 Library is specific to the shared
	// layout. Skip single-owner, custom and uninitialized containers.
	lib, err := group.OpenFile("Library", os.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
	if errors.Is(err, fs.ErrNotExist) || errors.Is(err, unix.ENOTDIR) || errors.Is(err, unix.ELOOP) {
		return nil
	}
	if err != nil {
		return err
	}
	defer lib.Close()
	var owner [8]byte
	var mode [2]byte
	if n, e := unix.Fgetxattr(int(lib.Fd()), "user.idroid.owner", owner[:]); e != nil || n != 8 || binary.LittleEndian.Uint64(owner[:]) != 0xfffffffefffffffe {
		return nil
	}
	if n, e := unix.Fgetxattr(int(lib.Fd()), "user.idroid.mode", mode[:]); e != nil || n != 2 || binary.LittleEndian.Uint16(mode[:]) != 0 {
		return nil
	}
	// Mark the root last, so an interrupted migration can resume.
	err = fs.WalkDir(group.FS(), "Library", func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if !d.IsDir() {
			return nil
		}
		f, err := group.OpenFile(p, os.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
		if err != nil {
			return err
		}
		defer f.Close()
		err = unix.Fsetxattr(int(f.Fd()), attr, child, unix.XATTR_CREATE)
		if errors.Is(err, unix.EEXIST) {
			var b [68]byte
			n, e := unix.Fgetxattr(int(f.Fd()), attr, b[:])
			if e != nil || n != len(child) || string(b[:]) != string(child) {
				return fs.SkipDir
			}
			return nil
		}
		return err
	})
	if err != nil {
		return err
	}
	return unix.Fsetxattr(int(root.Fd()), attr, parent, unix.XATTR_CREATE)
}
