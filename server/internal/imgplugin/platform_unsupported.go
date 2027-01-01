//go:build (!linux && !windows) || (linux && !amd64 && !arm64) || (windows && !amd64)

package imgplugin

import "unsafe"

const pluginsSupported = false

func platformLoadModule(string) (uintptr, error) {
	return 0, ErrPluginsUnsupported
}

func platformLookupEntry(uintptr) (uintptr, bool) {
	return 0, false
}

func platformUnloadModule(uintptr) {}

func newEntryFunc(uintptr) pluginEntryFunc {
	return func() unsafe.Pointer { return nil }
}

func newOpenFunc(uintptr) pluginOpenFunc {
	return nil
}

func newReadAtFunc(uintptr) pluginReadAtFunc {
	return nil
}

func newWriteAtFunc(uintptr) pluginWriteAtFunc {
	return nil
}

func newFillRangeFunc(uintptr) pluginFillRangeFunc {
	return nil
}

func newFlushFunc(uintptr) pluginFlushFunc {
	return nil
}

func newCloseFunc(uintptr) pluginCloseFunc {
	return nil
}

var _ = unsafe.Sizeof(0)
