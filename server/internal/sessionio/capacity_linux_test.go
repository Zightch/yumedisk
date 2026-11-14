//go:build linux && (amd64 || arm64)

package sessionio

import (
	"testing"
	"unsafe"
)

func TestTCPInfoLinuxLayout(t *testing.T) {
	if size := unsafe.Sizeof(tcpInfoLinux{}); size < 168 {
		t.Fatalf("tcpInfoLinux size = %d, want >= 168", size)
	}
	if offset := unsafe.Offsetof(tcpInfoLinux{}.BytesAcked); offset != 120 {
		t.Fatalf("BytesAcked offset = %d, want 120", offset)
	}
	if offset := unsafe.Offsetof(tcpInfoLinux{}.DeliveryRate); offset != 160 {
		t.Fatalf("DeliveryRate offset = %d, want 160", offset)
	}
}
