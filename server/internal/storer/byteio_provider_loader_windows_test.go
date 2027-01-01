//go:build windows && amd64

package storer

import (
	"fmt"
	"syscall"
)

func openProviderLibrary(path string) (handle, create, destroy uintptr, err error) {
	loaded, err := syscall.LoadLibrary(path)
	if err != nil {
		return 0, 0, 0, fmt.Errorf("LoadLibrary(%s): %w", path, err)
	}
	handle = uintptr(loaded)
	create, err = syscall.GetProcAddress(loaded, "byteio_test_provider_create")
	if err != nil {
		syscall.FreeLibrary(loaded)
		return 0, 0, 0, fmt.Errorf("create symbol: %w", err)
	}
	destroy, err = syscall.GetProcAddress(loaded, "byteio_test_provider_destroy")
	if err != nil {
		syscall.FreeLibrary(loaded)
		return 0, 0, 0, fmt.Errorf("destroy symbol: %w", err)
	}
	return handle, create, destroy, nil
}
