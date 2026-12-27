package storage

import (
	"bytes"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
)

func TestOpenDoesNotCreateMissingFileOrDirectory(t *testing.T) {
	t.Parallel()

	base := t.TempDir()
	missingParentPath := filepath.Join(base, "missing", "disk.raw")
	if _, err := Open(missingParentPath, false, true); err == nil {
		t.Fatal("open with missing parent should fail")
	}
	if _, err := os.Stat(filepath.Join(base, "missing")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("missing parent directory was created: %v", err)
	}
	if _, err := os.Stat(missingParentPath); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("missing file was created: %v", err)
	}

	missingFilePath := filepath.Join(base, "missing.raw")
	if _, err := Open(missingFilePath, false, true); err == nil {
		t.Fatal("open with missing file should fail")
	}
	if _, err := os.Stat(missingFilePath); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("missing file was created: %v", err)
	}
	if _, err := Open(missingFilePath, true, true); err == nil {
		t.Fatal("read-only open with missing file should fail")
	}
	if _, err := os.Stat(missingFilePath); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("read-only missing file was created: %v", err)
	}
}

type memoryHandle struct {
	data       []byte
	closeCalls int
}

func (h *memoryHandle) ReadAt(p []byte, off int64) (int, error) {
	if off < 0 || off >= int64(len(h.data)) {
		return 0, io.EOF
	}
	n := copy(p, h.data[off:])
	if n < len(p) {
		return n, io.EOF
	}
	return n, nil
}

func (h *memoryHandle) WriteAt(p []byte, off int64) (int, error) {
	if off < 0 || off+int64(len(p)) > int64(len(h.data)) {
		return 0, io.ErrShortWrite
	}
	return copy(h.data[off:], p), nil
}

func (h *memoryHandle) Close() error {
	h.closeCalls++
	return nil
}

func TestNewWithHandleReusesGateRangeAndContextChecks(t *testing.T) {
	t.Parallel()

	file := &memoryHandle{data: make([]byte, 16)}
	backend := NewWithHandle(file, "plugin.backend", false, 16, false)
	if backend.Size() != 16 {
		t.Fatalf("size = %d, want 16", backend.Size())
	}
	if backend.MmapActive() {
		t.Fatal("NewWithHandle should report mmap inactive")
	}
	if backend.ReadOnly() {
		t.Fatal("NewWithHandle should report read/write")
	}
	if backend.Path() != "plugin.backend" {
		t.Fatalf("path = %q", backend.Path())
	}
	if err := backend.ReadAt(10, make([]byte, 8)); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("out-of-range read = %v, want ErrOutOfRange", err)
	}
	if err := backend.WriteAt(0, make([]byte, 17)); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("out-of-range write = %v, want ErrOutOfRange", err)
	}

	data := []byte("PLUG")
	if err := backend.WriteAt(0, data); err != nil {
		t.Fatalf("write: %v", err)
	}
	readback := make([]byte, len(data))
	if err := backend.ReadAt(0, readback); err != nil {
		t.Fatalf("read: %v", err)
	}
	if !bytes.Equal(readback, data) {
		t.Fatalf("readback = %q, want %q", readback, data)
	}
	if err := backend.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if file.closeCalls != 1 {
		t.Fatalf("close count = %d, want 1", file.closeCalls)
	}
	if err := backend.ReadAt(0, make([]byte, 1)); !errors.Is(err, ErrIOFailed) {
		t.Fatalf("read after close = %v, want ErrIOFailed", err)
	}
}
