package main

import "C"
import (
	"sync"
	"unsafe"
	"yumedisk/byteio"
)

//export demo_use
func demo_use(raw unsafe.Pointer) C.int {
	io, err := byteio.FromC(raw)
	data := make([]byte, 5)
	if err != nil || io.SizeBytes() != 64 ||
		io.WriteAt(1, []byte("ABC")) != nil || io.FillRange(2, 1, '!') != nil ||
		io.Flush() != nil || io.ReadAt(0, data) != nil || string(data) != "\x00A!C\x00" ||
		io.WriteAt(64, nil) != nil || byteio.StatusOf(io.FillRange(64, 1, 0)) != byteio.StatusOutOfRange {
		return 1
	}
	return 0
}

type memory struct {
	mu   sync.Mutex
	data [64]byte
}

func (m *memory) SizeBytes() uint64 { return uint64(len(m.data)) }
func (m *memory) access(offset, n uint64, op func([]byte)) error {
	if offset > m.SizeBytes() || n > m.SizeBytes()-offset {
		return &byteio.Error{Status: byteio.StatusOutOfRange}
	}
	if n != 0 {
		m.mu.Lock()
		defer m.mu.Unlock()
		op(m.data[offset : offset+n])
	}
	return nil
}
func (m *memory) ReadAt(offset uint64, dst []byte) error {
	return m.access(offset, uint64(len(dst)), func(s []byte) { copy(dst, s) })
}
func (m *memory) WriteAt(offset uint64, src []byte) error {
	return m.access(offset, uint64(len(src)), func(s []byte) { copy(s, src) })
}
func (m *memory) FillRange(offset, n uint64, value byte) error {
	return m.access(offset, n, func(s []byte) {
		for i := range s {
			s[i] = value
		}
	})
}
func (m *memory) Flush() error { return nil }

//export demo_create
func demo_create() unsafe.Pointer {
	ptr, err := byteio.Export(&memory{})
	if err != nil {
		return nil
	}
	return ptr
}

//export demo_destroy
func demo_destroy(ptr unsafe.Pointer) { byteio.Free(ptr) }

func main() {}
