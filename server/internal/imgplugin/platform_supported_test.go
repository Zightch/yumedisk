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
	if got := unsafe.Sizeof(imgPluginDesc{}); got != 32 {
		t.Fatalf("imgPluginDesc size = %d, want 32", got)
	}
	if got := unsafe.Sizeof(imgOpenRequest{}); got != 40 {
		t.Fatalf("imgOpenRequest size = %d, want 40", got)
	}
	if got := unsafe.Sizeof(imgIO{}); got != 64 {
		t.Fatalf("imgIO size = %d, want 64", got)
	}
}
