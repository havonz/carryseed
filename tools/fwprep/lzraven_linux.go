// SPDX-License-Identifier: GPL-3.0-or-later

package main

// In Carryseed's VM, the Mac decodes an OTA's LZRaven blocks (aar.go): there is no other
// decoder for them. krun-vm (spikes/mac-gpu/krun-vm.c) answers on vsock port 5556 of the
// host: a request is the algorithm (libcompression's number), the stored size and the size
// unpacked, little-endian u32s, then the stored bytes; the answer is the size unpacked, or
// 0 when the block did not decode, then the bytes.

import (
	"encoding/binary"
	"fmt"
	"io"
	"os"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

const (
	decodePort = 5556
	// A block is answered in milliseconds. One that is not within this time has been seen to
	// stall on a vsock connection under load: it is asked again on a new connection.
	decodeTimeout = 30 * time.Second
	decodeTries   = 3
	// At most this many blocks at the Mac at once.
	decodeConns = 4
)

func init() { otaDecoder = hostDecoder }

func hostDecoder() (blockDecoder, func(), error) {
	pool := &decodePool{slots: make(chan struct{}, decodeConns)}
	conn, err := pool.get()
	if err != nil {
		return nil, nil, fmt.Errorf("the Mac's decoder (vsock port %d): %w", decodePort, err)
	}
	pool.put(conn)
	return pool.decode, pool.close, nil
}

type decodePool struct {
	mu    sync.Mutex
	idle  []*os.File
	all   []*os.File
	slots chan struct{}
}

func (p *decodePool) get() (*os.File, error) {
	p.mu.Lock()
	if n := len(p.idle); n > 0 {
		c := p.idle[n-1]
		p.idle = p.idle[:n-1]
		p.mu.Unlock()
		return c, nil
	}
	p.mu.Unlock()
	fd, err := unix.Socket(unix.AF_VSOCK, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	if err := unix.Connect(fd, &unix.SockaddrVM{CID: unix.VMADDR_CID_HOST, Port: decodePort}); err != nil {
		unix.Close(fd)
		return nil, err
	}
	// Non-blocking, so that the runtime's poller takes it and its reads and writes have deadlines.
	if err := unix.SetNonblock(fd, true); err != nil {
		unix.Close(fd)
		return nil, err
	}
	c := os.NewFile(uintptr(fd), "decoder")
	p.mu.Lock()
	p.all = append(p.all, c)
	p.mu.Unlock()
	return c, nil
}

func (p *decodePool) put(c *os.File) {
	p.mu.Lock()
	p.idle = append(p.idle, c)
	p.mu.Unlock()
}

func (p *decodePool) close() {
	p.mu.Lock()
	defer p.mu.Unlock()
	for _, c := range p.all {
		c.Close()
	}
	p.all, p.idle = nil, nil
}

func (p *decodePool) decode(algo byte, src, dst []byte) error {
	if algo != 'm' {
		return fmt.Errorf("pbz%c: %w", algo, errNoDecoder)
	}
	p.slots <- struct{}{}
	defer func() { <-p.slots }()
	var err error
	for try := 0; try < decodeTries; try++ {
		var undecodable bool
		if undecodable, err = p.once(src, dst); err == nil || undecodable {
			return err
		}
	}
	return fmt.Errorf("pbz: the Mac's decoder: %w", err)
}

// once asks for one block on one connection; undecodable says the Mac answered that the block
// does not decode, which another try does not change.
func (p *decodePool) once(src, dst []byte) (undecodable bool, err error) {
	c, err := p.get()
	if err != nil {
		return false, err
	}
	var head [12]byte
	binary.LittleEndian.PutUint32(head[0:], lzravenNumber)
	binary.LittleEndian.PutUint32(head[4:], uint32(len(src)))
	binary.LittleEndian.PutUint32(head[8:], uint32(len(dst)))
	var got [4]byte
	c.SetDeadline(time.Now().Add(decodeTimeout))
	if _, err = c.Write(head[:]); err == nil {
		if _, err = c.Write(src); err == nil {
			_, err = io.ReadFull(c, got[:])
		}
	}
	if err == nil && int(binary.LittleEndian.Uint32(got[:])) != len(dst) {
		undecodable, err = true, fmt.Errorf("pbz: the Mac could not decode an LZRaven block")
	}
	if err == nil {
		_, err = io.ReadFull(c, dst)
	}
	if err != nil {
		c.Close() // out of step with the stream: not for another block
		return undecodable, err
	}
	p.put(c)
	return false, nil
}
