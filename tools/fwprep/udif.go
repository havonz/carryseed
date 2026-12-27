// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"fmt"
	"io"
	"sort"
	"strconv"

	"github.com/blacktop/go-plist"
	"github.com/blacktop/lzfse-cgo"
	lru "github.com/hashicorp/golang-lru/v2"
	"golang.org/x/sync/singleflight"
)

// The pre-AEA restore images wrap APFS in a UDIF partition. Expose its blocks
// directly to the APFS readers so a first boot needn't store another disk image.
type udifReader struct {
	source  io.ReaderAt
	runs    []udifRun
	cache   *lru.Cache[int, []byte]
	pending singleflight.Group
}

type udifRun struct {
	kind                     uint32
	start, end, offset, size int64
}

const (
	udifRaw   = 1
	udifZero  = 2
	udifLZFSE = 0x80000007
)

func openUDIF(src io.ReaderAt, size int64, footer []byte) (*udifReader, int64, error) {
	be := binary.BigEndian
	xmlOffset, xmlSize := be.Uint64(footer[216:]), be.Uint64(footer[224:])
	if xmlSize == 0 || xmlSize > 16<<20 || xmlOffset > uint64(size-512) || xmlSize > uint64(size-512)-xmlOffset {
		return nil, 0, fmt.Errorf("invalid UDIF metadata range")
	}
	data := make([]byte, xmlSize)
	if _, err := src.ReadAt(data, int64(xmlOffset)); err != nil {
		return nil, 0, err
	}
	var doc struct {
		Resource struct {
			Blocks []struct {
				Name string
				Data []byte
			} `plist:"blkx,omitempty"`
		} `plist:"resource-fork,omitempty"`
	}
	if _, err := plist.Unmarshal(data, &doc); err != nil {
		return nil, 0, err
	}
	for _, block := range doc.Resource.Blocks {
		if block.Name != "Apple_APFS" {
			continue
		}
		b := block.Data
		if len(b) < 204 || string(b[:4]) != "mish" || uint64(be.Uint32(b[200:]))*40 != uint64(len(b)-204) {
			return nil, 0, fmt.Errorf("invalid UDIF APFS map")
		}
		sectors, base := be.Uint64(b[16:]), be.Uint64(b[24:])
		if sectors == 0 || sectors > 1<<31 || base > xmlOffset {
			return nil, 0, fmt.Errorf("invalid APFS partition range")
		}
		r := &udifReader{source: src}
		var end uint64
		for record := b[204:]; len(record) != 0; record = record[40:] {
			kind := be.Uint32(record)
			if kind == 0xffffffff {
				break
			}
			start, count := be.Uint64(record[8:]), be.Uint64(record[16:])
			offset, length := be.Uint64(record[24:]), be.Uint64(record[32:])
			if start != end || count == 0 || count > sectors-end || offset > xmlOffset-base || length > xmlOffset-base-offset {
				return nil, 0, fmt.Errorf("invalid UDIF extent at sector %d", start)
			}
			switch kind {
			case udifRaw:
				if length != count*512 {
					return nil, 0, fmt.Errorf("invalid UDIF raw block")
				}
			case udifZero:
				if length != 0 {
					return nil, 0, fmt.Errorf("invalid UDIF empty block")
				}
			case udifLZFSE:
				if length == 0 || length > 8<<20 || count > 16384 {
					return nil, 0, fmt.Errorf("invalid UDIF LZFSE block")
				}
			default:
				return nil, 0, fmt.Errorf("unsupported UDIF extent type %#x", kind)
			}
			end += count
			r.runs = append(r.runs, udifRun{kind, int64(start * 512), int64(end * 512), int64(base + offset), int64(length)})
		}
		if end != sectors {
			return nil, 0, fmt.Errorf("incomplete UDIF APFS map")
		}
		r.cache, _ = lru.New[int, []byte](32)
		return r, int64(sectors * 512), nil
	}
	return nil, 0, fmt.Errorf("UDIF image contains no APFS partition")
}

func (r *udifReader) ReadAt(p []byte, off int64) (int, error) {
	if off < 0 {
		return 0, fmt.Errorf("negative image offset")
	}
	n := 0
	for i := sort.Search(len(r.runs), func(i int) bool { return r.runs[i].end > off }); len(p) > 0; i++ {
		if i == len(r.runs) {
			return n, io.EOF
		}
		run := r.runs[i]
		dst := p[:min(int64(len(p)), run.end-off)]
		switch run.kind {
		case udifZero:
			clear(dst)
		case udifRaw:
			if got, err := r.source.ReadAt(dst, run.offset+off-run.start); err != nil {
				return n + got, err
			}
		case udifLZFSE:
			data, ok := r.cache.Get(i)
			if !ok {
				// Several APFS workers often need different pages of the same 1 MiB run.
				value, err, _ := r.pending.Do(strconv.Itoa(i), func() (any, error) {
					if cached, ok := r.cache.Get(i); ok {
						return cached, nil
					}
					packed := make([]byte, run.size)
					if _, err := r.source.ReadAt(packed, run.offset); err != nil {
						return nil, err
					}
					length := int(run.end - run.start)
					plain := make([]byte, length+1)
					if lzfse.DecodeBufferWithScratch(packed, plain, make([]byte, lzfse.DecodeScratchSize())) != length {
						return nil, fmt.Errorf("invalid LZFSE data in UDIF run %d", i)
					}
					r.cache.Add(i, plain[:length])
					return plain[:length], nil
				})
				if err != nil {
					return n, err
				}
				data = value.([]byte)
			}
			copy(dst, data[off-run.start:])
		}
		p = p[len(dst):]
		off += int64(len(dst))
		n += len(dst)
	}
	return n, nil
}
