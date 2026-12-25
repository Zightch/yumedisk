package storage

import (
	"errors"
	"math/bits"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
)

func requireMapped(t *testing.T, backend *Backend) {
	t.Helper()
	if _, ok := backend.file.(*mappedFile); ok {
		if !backend.MmapActive() {
			t.Fatal("expected active mmap state")
		}
		return
	}
	if bits.UintSize < 64 || (runtime.GOOS != "linux" && runtime.GOOS != "windows") {
		t.Skip("storage mmap unsupported on this platform")
	}
	t.Fatal("expected storage file to be mapped")
}

func TestMappedBackendReadWriteAndFileCoherence(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "disk.raw")
	if err := os.WriteFile(path, []byte("0123456789"), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	backend, err := Open(path, false, true)
	if err != nil {
		t.Fatalf("open mapped backend: %v", err)
	}
	t.Cleanup(func() { _ = backend.Close() })
	requireMapped(t, backend)

	buf := make([]byte, 4)
	if err := backend.ReadAt(2, buf); err != nil {
		t.Fatalf("read at: %v", err)
	}
	if string(buf) != "2345" {
		t.Fatalf("read mismatch: %q", string(buf))
	}

	if err := backend.WriteAt(5, []byte("AB")); err != nil {
		t.Fatalf("write at: %v", err)
	}
	updated, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read updated file: %v", err)
	}
	if string(updated) != "01234AB789" {
		t.Fatalf("updated content mismatch: %q", string(updated))
	}

	external, err := os.OpenFile(path, os.O_WRONLY, 0)
	if err != nil {
		t.Fatalf("open external writer: %v", err)
	}
	if _, err := external.WriteAt([]byte("ZZ"), 0); err != nil {
		_ = external.Close()
		t.Fatalf("external write: %v", err)
	}
	if err := external.Close(); err != nil {
		t.Fatalf("close external writer: %v", err)
	}
	if err := backend.ReadAt(0, buf); err != nil {
		t.Fatalf("read after external write: %v", err)
	}
	if string(buf) != "ZZ23" {
		t.Fatalf("mapped read did not see external write: %q", string(buf))
	}
}

func TestMappedBackendReadOnlyAndOutOfRange(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "disk.raw")
	if err := os.WriteFile(path, []byte("0123456789"), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	readOnly, err := Open(path, true, true)
	if err != nil {
		t.Fatalf("open read-only mapped backend: %v", err)
	}
	t.Cleanup(func() { _ = readOnly.Close() })
	requireMapped(t, readOnly)

	buf := make([]byte, 4)
	if err := readOnly.ReadAt(0, buf); err != nil {
		t.Fatalf("read-only read: %v", err)
	}
	if string(buf) != "0123" {
		t.Fatalf("read-only read mismatch: %q", string(buf))
	}
	if err := readOnly.WriteAt(0, []byte("X")); !errors.Is(err, ErrReadOnly) {
		t.Fatalf("expected read-only error, got %v", err)
	}
	if err := readOnly.ReadAt(9, make([]byte, 2)); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("expected out-of-range error, got %v", err)
	}

	writable, err := Open(path, false, true)
	if err != nil {
		t.Fatalf("open mapped backend: %v", err)
	}
	t.Cleanup(func() { _ = writable.Close() })
	if err := writable.WriteAt(9, []byte("XY")); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("expected write out-of-range error, got %v", err)
	}
}

func TestOpenWithoutMmapKeepsFileHandle(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "disk.raw")
	if err := os.WriteFile(path, []byte("0123456789"), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	backend, err := Open(path, false, false)
	if err != nil {
		t.Fatalf("open backend: %v", err)
	}
	t.Cleanup(func() { _ = backend.Close() })
	if _, ok := backend.file.(*os.File); !ok {
		t.Fatalf("expected plain file handle, got %T", backend.file)
	}
	if backend.MmapActive() {
		t.Fatal("expected mmap inactive when disabled")
	}
	if err := backend.WriteAt(0, []byte("XY")); err != nil {
		t.Fatalf("write: %v", err)
	}
	buf := make([]byte, 2)
	if err := backend.ReadAt(0, buf); err != nil {
		t.Fatalf("read: %v", err)
	}
	if string(buf) != "XY" {
		t.Fatalf("read mismatch: %q", string(buf))
	}
}

func TestOpenEmptyFileSkipsMmap(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "empty.raw")
	if err := os.WriteFile(path, nil, 0o644); err != nil {
		t.Fatalf("write empty raw file: %v", err)
	}

	backend, err := Open(path, false, true)
	if err != nil {
		t.Fatalf("open empty backend: %v", err)
	}
	t.Cleanup(func() { _ = backend.Close() })
	if backend.Size() != 0 {
		t.Fatalf("size = %d, want 0", backend.Size())
	}
	if backend.MmapActive() {
		t.Fatal("expected mmap inactive for empty file")
	}
	if err := backend.ReadAt(0, make([]byte, 1)); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("expected out-of-range error, got %v", err)
	}
}

func TestMappedBackendConcurrentAccessAndClose(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	backend, err := Open(path, false, true)
	if err != nil {
		t.Fatalf("open mapped backend: %v", err)
	}
	t.Cleanup(func() { _ = backend.Close() })
	requireMapped(t, backend)

	stop := make(chan struct{})
	var wg sync.WaitGroup
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func(index int) {
			defer wg.Done()
			buf := make([]byte, 64)
			for {
				select {
				case <-stop:
					return
				default:
				}
				offset := uint64((index * 64) % 4096)
				if index%2 == 0 {
					_ = backend.ReadAt(offset, buf)
				} else {
					_ = backend.WriteAt(offset, buf)
				}
			}
		}(i)
	}

	closeDone := make(chan error, 1)
	go func() { closeDone <- backend.Close() }()
	select {
	case err := <-closeDone:
		if err != nil {
			t.Fatalf("close failed: %v", err)
		}
	case <-t.Context().Done():
		t.Fatal("close did not finish")
	}
	close(stop)
	wg.Wait()

	if err := backend.ReadAt(0, make([]byte, 1)); !errors.Is(err, ErrIOFailed) {
		t.Fatalf("expected io failed after close, got %v", err)
	}
}
