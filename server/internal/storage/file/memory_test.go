package filestorage

import (
	"bytes"
	"strings"
	"testing"
)

func TestMemoryBackendRoundTrip(t *testing.T) {
	backend, err := NewMemory(4096)
	if err != nil {
		t.Fatalf("new memory backend: %v", err)
	}
	if backend.Size() != 4096 {
		t.Fatalf("size = %d, want 4096", backend.Size())
	}
	if !strings.HasPrefix(backend.Path(), "ram:") {
		t.Fatalf("path = %q, want ram prefix", backend.Path())
	}
	if backend.ReadOnly() {
		t.Fatal("memory backend should be writable")
	}

	data := []byte("YUMEDISK")
	if err := backend.WriteAt(16, data); err != nil {
		t.Fatalf("write: %v", err)
	}
	got := make([]byte, len(data))
	if err := backend.ReadAt(16, got); err != nil {
		t.Fatalf("read: %v", err)
	}
	if !bytes.Equal(got, data) {
		t.Fatalf("read = %q, want %q", got, data)
	}

	if err := backend.ReadAt(4095, make([]byte, 2)); err != ErrOutOfRange {
		t.Fatalf("out-of-range read = %v, want %v", err, ErrOutOfRange)
	}
	if err := backend.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if err := backend.ReadAt(0, make([]byte, 1)); err != ErrIOFailed {
		t.Fatalf("read after close = %v, want %v", err, ErrIOFailed)
	}
	if _, err := NewMemory(0); err == nil {
		t.Fatal("zero-sized memory backend should fail")
	}
}
