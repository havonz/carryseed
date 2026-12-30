// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"os"
	"path/filepath"
	"testing"

	"golang.org/x/sys/unix"
)

func TestRestoreSystemGroupACLs(t *testing.T) {
	root := t.TempDir()
	name := "systemgroup.example"
	container := filepath.Join(root, "private/var/containers/Shared/SystemGroup", name)
	lib := filepath.Join(container, "Library")
	child := filepath.Join(lib, "Caches")
	custom := filepath.Join(lib, "Custom")
	outside := t.TempDir()
	for _, p := range []string{child, filepath.Join(custom, "Inner"), filepath.Join(root, "private/etc"), filepath.Join(root, registryDir)} {
		if err := os.MkdirAll(p, 0755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(root, "private/etc/group"), []byte("systemusers:*:299:mobile\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(container, mcmMetadataFile), map[string]any{
		"MCMMetadataContentClass": 13, "MCMMetadataIdentifier": name, "MCMMetadataSchemaVersion": 2,
		"MCMMetadataOwnership": map[string]any{"version": 1, "uid": 0, "gid": 0, "mode": "u+rwx,g+rx,o+rx"},
	}); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(lib, "link")); err != nil {
		t.Fatal(err)
	}
	data := filepath.Join(child, "existing")
	if err := os.WriteFile(data, []byte("unchanged"), 0600); err != nil {
		t.Fatal(err)
	}
	set := func(path, key string, b []byte) {
		t.Helper()
		if err := unix.Setxattr(path, key, b, 0); err != nil {
			t.Fatal(err)
		}
	}
	get := func(path string) []byte {
		t.Helper()
		var b [128]byte
		n, err := unix.Getxattr(path, "user.idroid.acl", b[:])
		if errors.Is(err, unix.ENODATA) {
			return nil
		}
		if err != nil {
			t.Fatal(err)
		}
		return b[:n]
	}
	set(lib, "user.idroid.owner", []byte{254, 255, 255, 255, 254, 255, 255, 255})
	set(lib, "user.idroid.mode", []byte{0, 0})
	// An explicit empty ACL is not the same as missing metadata.
	empty := make([]byte, 44)
	binary.LittleEndian.PutUint32(empty, 0x012cc16d)
	set(custom, "user.idroid.acl", empty)
	if err := restoreSystemGroupACLs(root); err != nil {
		t.Fatal(err)
	}
	parent, inherited := get(container), get(child)
	if len(parent) != 92 || binary.LittleEndian.Uint32(parent[36:]) != 2 ||
		binary.BigEndian.Uint32(parent[56:]) != 299 || binary.LittleEndian.Uint32(parent[60:]) != 0x161 ||
		binary.LittleEndian.Uint32(parent[88:]) != 0x624 {
		t.Fatalf("unexpected parent ACL %x", parent)
	}
	if len(inherited) != 68 || !bytes.Equal(inherited, get(lib)) ||
		binary.LittleEndian.Uint32(inherited[60:]) != 0x71 || binary.LittleEndian.Uint32(inherited[64:]) != 0x3ffe {
		t.Fatalf("unexpected inherited ACL %x", inherited)
	}
	if !bytes.Equal(get(custom), empty) || get(filepath.Join(custom, "Inner")) != nil || get(outside) != nil || get(data) != nil || read(t, data) != "unchanged" {
		t.Fatal("migration left its intended scope")
	}
	if err := unix.Removexattr(child, "user.idroid.acl"); err != nil {
		t.Fatal(err)
	}
	if err := unix.Removexattr(container, "user.idroid.acl"); err != nil {
		t.Fatal(err)
	}
	if err := restoreSystemGroupACLs(root); err != nil {
		t.Fatal(err)
	}
	if get(child) != nil || get(container) != nil {
		t.Fatal("subsequent boot restored deliberately removed ACLs")
	}
}
