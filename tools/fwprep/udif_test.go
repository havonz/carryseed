// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"encoding/binary"
	"github.com/blacktop/go-plist"
	"github.com/blacktop/lzfse-cgo"
	"io"
	"testing"
)

func TestRestorePartition(t *testing.T) {
	// A read can span a raw run, a hole and a compressed run, in that order.
	raw := bytes.Repeat([]byte{'a'}, 512)
	plain := bytes.Repeat([]byte("test"), 1024)
	packed := lzfse.EncodeBuffer(plain)
	body := append(raw, packed...)
	table := make([]byte, 204+4*40)
	copy(table, "mish")
	be := binary.BigEndian
	be.PutUint64(table[16:], 10)
	be.PutUint32(table[200:], 4)
	for i, entry := range []struct {
		kind                        uint32
		start, count, offset, bytes uint64
	}{
		{udifRaw, 0, 1, 0, 512}, {udifZero, 1, 1, 0, 0}, {udifLZFSE, 2, 8, 512, uint64(len(packed))}, {0xffffffff, 10, 0, 0, 0},
	} {
		b := table[204+i*40:]
		be.PutUint32(b, entry.kind)
		be.PutUint64(b[8:], entry.start)
		be.PutUint64(b[16:], entry.count)
		be.PutUint64(b[24:], entry.offset)
		be.PutUint64(b[32:], entry.bytes)
	}
	fixture := func() (*image, error) {
		metadata, err := plist.Marshal(map[string]any{"resource-fork": map[string]any{"blkx": []any{map[string]any{"Name": "Apple_APFS", "Data": table}}}}, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		f := make([]byte, 512)
		copy(f, "koly")
		be.PutUint64(f[216:], uint64(len(body)))
		be.PutUint64(f[224:], uint64(len(metadata)))
		file := bytes.Join([][]byte{body, metadata, f}, nil)
		return openImageSource("fixture.dmg", bytes.NewReader(file), int64(len(file)))
	}
	im, err := fixture()
	if err != nil {
		t.Fatal(err)
	}
	want := bytes.Join([][]byte{raw, make([]byte, 512), plain}, nil)
	if im.size != int64(len(want)) {
		t.Fatal(im.size)
	}
	for _, off := range []int{490, 1137, len(want)} {
		dst := make([]byte, len(want))
		n, err := im.source.ReadAt(dst, int64(off))
		if err != io.EOF || !bytes.Equal(dst[:n], want[off:]) {
			t.Errorf("offset %d: n=%d err=%v", off, n, err)
		}
	}
	be.PutUint64(table[204+40+8:], 2)
	if _, err = fixture(); err == nil {
		t.Fatal("accepted a gap in the partition")
	}
}
