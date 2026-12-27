//go:build windows && amd64

package imgplugin

import (
	"fmt"
	"syscall"
	"unsafe"
)

var (
	kernel32           = syscall.NewLazyDLL("kernel32.dll")
	procLoadLibraryExW = kernel32.NewProc("LoadLibraryExW")
)

func platformLoadModule(path string) (uintptr, error) {
	pathPointer, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return 0, err
	}
	const (
		loadLibrarySearchDllLoadDir     = 0x0000_0100
		loadLibrarySearchApplicationDir = 0x0000_0200
		loadLibrarySearchDefaultDirs    = 0x0000_1000
	)
	handle, _, callErr := procLoadLibraryExW.Call(
		uintptr(unsafe.Pointer(pathPointer)),
		0,
		loadLibrarySearchDllLoadDir|loadLibrarySearchApplicationDir|loadLibrarySearchDefaultDirs,
	)
	if handle == 0 {
		if callErr != nil && callErr != syscall.Errno(0) {
			return 0, fmt.Errorf("LoadLibraryExW failed for %s: %w", path, callErr)
		}
		return 0, fmt.Errorf("LoadLibraryExW failed for %s", path)
	}
	return handle, nil
}

func platformLookupEntry(handle uintptr) (uintptr, bool) {
	address, err := syscall.GetProcAddress(syscall.Handle(handle), EntrySymbol)
	if err != nil || address == 0 {
		return 0, false
	}
	return address, true
}

func platformUnloadModule(handle uintptr) {
	_ = syscall.FreeLibrary(syscall.Handle(handle))
}
