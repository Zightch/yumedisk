//go:build (linux && (amd64 || arm64)) || (windows && amd64)

package imgplugin

import (
	"runtime"
	"unsafe"

	"github.com/ebitengine/purego"
)

const pluginsSupported = true

func init() {
	if unsafe.Sizeof(imgPluginDesc{}) != 32 ||
		unsafe.Sizeof(imgOpenRequest{}) != 40 ||
		unsafe.Sizeof(imgOpenResult{}) != 8 ||
		unsafe.Sizeof(imgInstance{}) != 88 {
		panic("image plugin ABI layout mismatch on 64-bit target")
	}
}

func newEntryFunc(addr uintptr) pluginEntryFunc {
	var fn pluginEntryFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

func newOpenFunc(addr uintptr) pluginOpenFunc {
	if addr == 0 {
		return nil
	}
	var fn pluginOpenFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

func newReadAtFunc(addr uintptr) pluginReadAtFunc {
	if addr == 0 {
		return nil
	}
	var fn pluginReadAtFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

func newWriteAtFunc(addr uintptr) pluginWriteAtFunc {
	if addr == 0 {
		return nil
	}
	var fn pluginWriteAtFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

func newFillRangeFunc(addr uintptr) pluginFillRangeFunc {
	if addr == 0 {
		return nil
	}
	var fn pluginFillRangeFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

func newFlushFunc(addr uintptr) pluginFlushFunc {
	if addr == 0 {
		return nil
	}
	var fn pluginFlushFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

func newCloseFunc(addr uintptr) pluginCloseFunc {
	if addr == 0 {
		return nil
	}
	var fn pluginCloseFunc
	purego.RegisterFunc(&fn, addr)
	return fn
}

var _ = runtime.KeepAlive
