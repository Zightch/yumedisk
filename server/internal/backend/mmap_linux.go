//go:build linux

package backend

import (
	"math/bits"
	"os"
	"syscall"
	"unsafe"
)

type mappingHandle struct{}

func openMappedFile(file *os.File, size uint64, readOnly bool) ([]byte, mappingHandle, error) {
	if bits.UintSize < 64 || size > uint64(maxInt) {
		return nil, mappingHandle{}, errMmapUnsupported
	}
	prot := syscall.PROT_READ
	if !readOnly {
		prot |= syscall.PROT_WRITE
	}
	region, err := syscall.Mmap(int(file.Fd()), 0, int(size), prot, syscall.MAP_SHARED)
	if err != nil {
		return nil, mappingHandle{}, err
	}
	region = region[:len(region):len(region)]
	return region, mappingHandle{}, nil
}

func syncMappedRegion(region []byte, _ mappingHandle) error {
	if len(region) == 0 {
		return nil
	}
	_, _, errno := syscall.Syscall(
		syscall.SYS_MSYNC,
		uintptr(unsafe.Pointer(&region[0])),
		uintptr(len(region)),
		uintptr(syscall.MS_SYNC),
	)
	if errno != 0 {
		return errno
	}
	return nil
}

func closeMappedRegion(region []byte, _ mappingHandle) error {
	if len(region) == 0 {
		return nil
	}
	return syscall.Munmap(region)
}
