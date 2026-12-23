//go:build windows

package storage

import (
	"math/bits"
	"os"
	"syscall"
	"unsafe"
)

type mappingHandle = syscall.Handle

func openMappedFile(file *os.File, size uint64, readOnly bool) (fileHandle, error) {
	if bits.UintSize < 64 || size > uint64(maxInt) {
		return nil, errMmapUnsupported
	}
	protection := uint32(syscall.PAGE_READWRITE)
	access := uint32(syscall.FILE_MAP_READ | syscall.FILE_MAP_WRITE)
	if readOnly {
		protection = syscall.PAGE_READONLY
		access = syscall.FILE_MAP_READ
	}
	section, err := syscall.CreateFileMapping(syscall.Handle(file.Fd()), nil, protection, 0, 0, nil)
	if err != nil {
		return nil, err
	}
	addr, err := syscall.MapViewOfFile(section, access, 0, 0, uintptr(size))
	if err != nil {
		_ = syscall.CloseHandle(section)
		return nil, err
	}
	// MapViewOfFile 用 uintptr 返回视图地址，按位转成指针。
	var view unsafe.Pointer
	*(*uintptr)(unsafe.Pointer(&view)) = addr
	return &mappedFile{
		file:     file,
		region:   unsafe.Slice((*byte)(view), int(size)),
		platform: section,
	}, nil
}

func unmapRegion(region []byte, section mappingHandle) error {
	unmapErr := syscall.UnmapViewOfFile(uintptr(unsafe.Pointer(&region[0])))
	closeErr := syscall.CloseHandle(section)
	if unmapErr != nil {
		return unmapErr
	}
	return closeErr
}
