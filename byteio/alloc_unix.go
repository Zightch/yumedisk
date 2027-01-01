//go:build linux || darwin || freebsd || netbsd

package byteio

import (
	"syscall"
	"unsafe"
)

func allocNative(size uintptr) (unsafe.Pointer, error) {
	mem, err := syscall.Mmap(-1, 0, int(size),
		syscall.PROT_READ|syscall.PROT_WRITE,
		syscall.MAP_PRIVATE|syscall.MAP_ANON)
	if err != nil {
		return nil, err
	}
	for i := range mem {
		mem[i] = 0
	}
	return unsafe.Pointer(&mem[0]), nil
}

func freeNative(ptr unsafe.Pointer, size uintptr) {
	if ptr == nil {
		return
	}
	mem := unsafe.Slice((*byte)(ptr), int(size))
	_ = syscall.Munmap(mem)
}
