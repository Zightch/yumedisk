//go:build windows

package main

import (
	"fmt"
	"syscall"
)

type providerLib struct {
	handle  uintptr
	create  uintptr
	destroy uintptr
}

func loadProvider(path string) (*providerLib, error) {
	handle, err := syscall.LoadLibrary(path)
	if err != nil {
		return nil, fmt.Errorf("LoadLibrary(%s): %w", path, err)
	}
	create, err := syscall.GetProcAddress(syscall.Handle(handle), "byteio_test_provider_create")
	if err != nil {
		syscall.FreeLibrary(syscall.Handle(handle))
		return nil, fmt.Errorf("create symbol: %w", err)
	}
	destroy, err := syscall.GetProcAddress(syscall.Handle(handle), "byteio_test_provider_destroy")
	if err != nil {
		syscall.FreeLibrary(syscall.Handle(handle))
		return nil, fmt.Errorf("destroy symbol: %w", err)
	}
	return &providerLib{
		handle:  uintptr(handle),
		create:  uintptr(create),
		destroy: uintptr(destroy),
	}, nil
}

func (p *providerLib) close() {
	_ = syscall.FreeLibrary(syscall.Handle(p.handle))
}
