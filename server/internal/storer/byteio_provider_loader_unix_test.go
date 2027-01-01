//go:build linux && (amd64 || arm64)

package storer

import (
	"fmt"

	"github.com/ebitengine/purego"
)

func openProviderLibrary(path string) (handle, create, destroy uintptr, err error) {
	handle, err = purego.Dlopen(path, purego.RTLD_NOW|purego.RTLD_LOCAL)
	if err != nil {
		return 0, 0, 0, fmt.Errorf("dlopen(%s): %w", path, err)
	}
	create, err = purego.Dlsym(handle, "byteio_test_provider_create")
	if err != nil {
		purego.Dlclose(handle)
		return 0, 0, 0, fmt.Errorf("create symbol: %w", err)
	}
	destroy, err = purego.Dlsym(handle, "byteio_test_provider_destroy")
	if err != nil {
		purego.Dlclose(handle)
		return 0, 0, 0, fmt.Errorf("destroy symbol: %w", err)
	}
	return handle, create, destroy, nil
}
