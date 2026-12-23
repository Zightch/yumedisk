//go:build linux

package storage

import (
	"math/bits"
	"os"
	"syscall"
)

type mappingHandle struct{}

func openMappedFile(file *os.File, size uint64, readOnly bool) (fileHandle, error) {
	if bits.UintSize < 64 || size > uint64(maxInt) {
		return nil, errMmapUnsupported
	}
	prot := syscall.PROT_READ
	if !readOnly {
		prot |= syscall.PROT_WRITE
	}
	region, err := syscall.Mmap(int(file.Fd()), 0, int(size), prot, syscall.MAP_SHARED)
	if err != nil {
		return nil, err
	}
	return &mappedFile{file: file, region: region}, nil
}

func unmapRegion(region []byte, _ mappingHandle) error {
	return syscall.Munmap(region)
}
