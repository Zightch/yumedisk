//go:build linux || darwin || freebsd || netbsd

package main

import (
	"fmt"

	"github.com/ebitengine/purego"
)

type providerLib struct {
	handle  uintptr
	create  uintptr
	destroy uintptr
}

func loadProvider(path string) (*providerLib, error) {
	handle, err := purego.Dlopen(path, purego.RTLD_NOW|purego.RTLD_LOCAL)
	if err != nil {
		return nil, fmt.Errorf("dlopen(%s): %w", path, err)
	}
	create, err := purego.Dlsym(handle, "byteio_test_provider_create")
	if err != nil {
		purego.Dlclose(handle)
		return nil, fmt.Errorf("create symbol: %w", err)
	}
	destroy, err := purego.Dlsym(handle, "byteio_test_provider_destroy")
	if err != nil {
		purego.Dlclose(handle)
		return nil, fmt.Errorf("destroy symbol: %w", err)
	}
	return &providerLib{handle: handle, create: create, destroy: destroy}, nil
}

func (p *providerLib) close() {
	_ = purego.Dlclose(p.handle)
}
