//go:build windows

package backend

import (
	"errors"
	"math/bits"
	"os"
	"syscall"
	"unsafe"
)

type mappingHandle = syscall.Handle

func openMappedFile(file *os.File, size uint64, readOnly bool) ([]byte, mappingHandle, error) {
	if bits.UintSize < 64 || size > uint64(maxInt) {
		return nil, 0, errMmapUnsupported
	}
	protection := uint32(syscall.PAGE_READWRITE)
	access := uint32(syscall.FILE_MAP_READ | syscall.FILE_MAP_WRITE)
	if readOnly {
		protection = syscall.PAGE_READONLY
		access = syscall.FILE_MAP_READ
	}
	section, err := syscall.CreateFileMapping(syscall.Handle(file.Fd()), nil, protection, 0, 0, nil)
	if err != nil {
		return nil, 0, err
	}
	addr, err := syscall.MapViewOfFile(section, access, 0, 0, uintptr(size))
	if err != nil {
		_ = syscall.CloseHandle(section)
		return nil, 0, err
	}
	var view unsafe.Pointer
	*(*uintptr)(unsafe.Pointer(&view)) = addr
	region := unsafe.Slice((*byte)(view), int(size))
	region = region[:len(region):len(region)]
	return region, section, nil
}

func syncMappedRegion(region []byte, _ mappingHandle) error {
	if len(region) == 0 {
		return nil
	}
	return syscall.FlushViewOfFile(uintptr(unsafe.Pointer(&region[0])), uintptr(len(region)))
}

func closeMappedRegion(region []byte, section mappingHandle) error {
	var errs []error
	if len(region) != 0 {
		if err := syscall.UnmapViewOfFile(uintptr(unsafe.Pointer(&region[0]))); err != nil {
			errs = append(errs, err)
		}
	}
	if section != 0 {
		if err := syscall.CloseHandle(section); err != nil {
			errs = append(errs, err)
		}
	}
	return errors.Join(errs...)
}
