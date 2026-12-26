// SPDX-License-Identifier: GPL-3.0-or-later

//go:build darwin

package main

// On a Mac the system's compression library decodes an OTA's blocks itself (aar.go), so a
// host fwprep can look into one. It has LZRaven from macOS 27.

/*
#cgo LDFLAGS: -lcompression
#include <compression.h>

static int has_lzraven(void) {
    if (__builtin_available(macOS 27.0, *)) return 1;
    return 0;
}
*/
import "C"

import (
	"fmt"
	"unsafe"
)

func init() {
	otaDecoder = func() (blockDecoder, func(), error) {
		if C.has_lzraven() == 0 {
			return nil, nil, fmt.Errorf("LZRaven requires macOS 27 or later: %w", errNoDecoder)
		}
		return macDecode, func() {}, nil
	}
}

func macDecode(algo byte, src, dst []byte) error {
	if algo != 'm' {
		return fmt.Errorf("pbz%c: %w", algo, errNoDecoder)
	}
	if len(src) == 0 || len(dst) == 0 {
		return fmt.Errorf("pbz: empty block")
	}
	n := C.compression_decode_buffer((*C.uint8_t)(unsafe.Pointer(&dst[0])), C.size_t(len(dst)),
		(*C.uint8_t)(unsafe.Pointer(&src[0])), C.size_t(len(src)), nil, C.compression_algorithm(lzravenNumber))
	if int(n) != len(dst) {
		return fmt.Errorf("pbz: LZRaven block unpacked to %d bytes, not %d", int(n), len(dst))
	}
	return nil
}
