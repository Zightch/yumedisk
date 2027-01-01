package main

/*
#include <stdint.h>
*/
import "C"

import (
	"runtime"
	"sync"
	"unsafe"

	"yumedisk/byteio"
)

const (
	flagReadOnly   = 1 << 0
	flagFailRead   = 1 << 1
	flagFailWrite  = 1 << 2
	flagFailFill   = 1 << 3
	flagFailFlush  = 1 << 4
	flagShortRead  = 1 << 5
	flagShortWrite = 1 << 6
	flagGCStress   = 1 << 7
)

type memory struct {
	mu    sync.Mutex
	data  []byte
	flags uint32
}

func (m *memory) SizeBytes() uint64 {
	return uint64(len(m.data))
}

func (m *memory) ReadAt(offset uint64, buffer []byte) error {
	if m.flags&flagGCStress != 0 {
		runtime.GC()
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if offset > uint64(len(m.data)) || uint64(len(buffer)) > uint64(len(m.data))-offset {
		return &byteio.Error{Status: byteio.StatusOutOfRange}
	}
	if len(buffer) == 0 {
		return nil
	}
	if m.flags&flagFailRead != 0 {
		return &byteio.Error{Status: byteio.StatusIOError}
	}
	if m.flags&flagShortRead != 0 && len(buffer) > 1 {
		buffer[0] = m.data[offset]
		return &byteio.Error{Status: byteio.StatusIOError}
	}
	copy(buffer, m.data[offset:offset+uint64(len(buffer))])
	return nil
}

func (m *memory) WriteAt(offset uint64, data []byte) error {
	if m.flags&flagGCStress != 0 {
		runtime.GC()
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if offset > uint64(len(m.data)) || uint64(len(data)) > uint64(len(m.data))-offset {
		return &byteio.Error{Status: byteio.StatusOutOfRange}
	}
	if len(data) == 0 {
		return nil
	}
	if m.flags&flagReadOnly != 0 {
		return &byteio.Error{Status: byteio.StatusReadOnly}
	}
	if m.flags&flagFailWrite != 0 {
		return &byteio.Error{Status: byteio.StatusIOError}
	}
	if m.flags&flagShortWrite != 0 && len(data) > 1 {
		m.data[offset] = data[0]
		return &byteio.Error{Status: byteio.StatusIOError}
	}
	copy(m.data[offset:offset+uint64(len(data))], data)
	return nil
}

func (m *memory) FillRange(offset, length uint64, value byte) error {
	if m.flags&flagGCStress != 0 {
		runtime.GC()
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if offset > uint64(len(m.data)) || length > uint64(len(m.data))-offset {
		return &byteio.Error{Status: byteio.StatusOutOfRange}
	}
	if length == 0 {
		return nil
	}
	if m.flags&flagReadOnly != 0 {
		return &byteio.Error{Status: byteio.StatusReadOnly}
	}
	if m.flags&flagFailFill != 0 {
		return &byteio.Error{Status: byteio.StatusIOError}
	}
	for i := offset; i < offset+length; i++ {
		m.data[i] = value
	}
	return nil
}

func (m *memory) Flush() error {
	if m.flags&flagGCStress != 0 {
		runtime.GC()
	}
	if m.flags&flagFailFlush != 0 {
		return &byteio.Error{Status: byteio.StatusIOError}
	}
	return nil
}

//export byteio_test_provider_create
func byteio_test_provider_create(size C.uint64_t, flags C.uint32_t) unsafe.Pointer {
	if uint64(size) > 0x7fffffff {
		return nil
	}
	m := &memory{data: make([]byte, int(size)), flags: uint32(flags)}
	ptr, err := byteio.Export(m)
	if err != nil {
		return nil
	}
	return ptr
}

//export byteio_test_provider_destroy
func byteio_test_provider_destroy(io unsafe.Pointer) {
	_ = byteio.Free(io)
}

func main() {}
