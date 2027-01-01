//go:build (linux && (amd64 || arm64)) || (windows && amd64)

package imgplugin

import (
	"testing"
	"unsafe"
)

func TestPluginSupportedPlatformAndABISizes(t *testing.T) {
	if !PluginsSupported() {
		t.Fatal("expected supported plugin platform")
	}
	if ABIVersion != 2 {
		t.Fatalf("ABIVersion = %d, want 2", ABIVersion)
	}
	if got := unsafe.Sizeof(imgPluginDesc{}); got != 32 {
		t.Fatalf("imgPluginDesc size = %d, want 32", got)
	}
	if got := unsafe.Sizeof(imgOpenRequest{}); got != 40 {
		t.Fatalf("imgOpenRequest size = %d, want 40", got)
	}
	if got := unsafe.Sizeof(imgOpenResult{}); got != 8 {
		t.Fatalf("imgOpenResult size = %d, want 8", got)
	}
	if got := unsafe.Sizeof(imgInstance{}); got != 88 {
		t.Fatalf("imgInstance size = %d, want 88", got)
	}
	var instance imgInstance
	if unsafe.Offsetof(instance.Context) != 0 ||
		unsafe.Offsetof(instance.IO) != 8 ||
		unsafe.Offsetof(instance.Resize) != 64 ||
		unsafe.Offsetof(instance.ImageState) != 72 ||
		unsafe.Offsetof(instance.Close) != 80 {
		t.Fatal("imgInstance field offsets do not match ABI 2")
	}
}
