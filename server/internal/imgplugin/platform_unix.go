//go:build linux && (amd64 || arm64)

package imgplugin

import "github.com/ebitengine/purego"

func platformLoadModule(path string) (uintptr, error) {
	return purego.Dlopen(path, purego.RTLD_NOW|purego.RTLD_LOCAL)
}

func platformLookupEntry(handle uintptr) (uintptr, bool) {
	addr, err := purego.Dlsym(handle, EntrySymbol)
	if err != nil || addr == 0 {
		return 0, false
	}
	return addr, true
}

func platformUnloadModule(handle uintptr) {
	_ = purego.Dlclose(handle)
}
