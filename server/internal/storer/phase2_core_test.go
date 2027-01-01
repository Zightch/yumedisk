package storer

import (
	"errors"
	"strings"
	"sync/atomic"
	"testing"

	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/storage"
)

func TestNewCoreReleasesPreparedOnExportCreationFailures(t *testing.T) {
	oldGenerate := generateBackendID
	defer func() { generateBackendID = oldGenerate }()
	generateBackendID = func([]byte) error { return errors.New("injected backend id failure") }

	var closes atomic.Int32
	prepared, err := backend.NewPrepared(
		storage.NewMemoryAccess(make([]byte, 64), false),
		backend.Info{Format: "ram", Source: backend.SourceRAM, Path: "ram:test"},
		nil,
		func() error {
			closes.Add(1)
			return nil
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	_, err = NewCore(prepared, CoreConfig{ClaimCodeRW: newTestClaimCode(t)})
	if err == nil {
		t.Fatal("expected backend id failure")
	}
	if closes.Load() != 1 {
		t.Fatalf("prepared closes = %d, want 1", closes.Load())
	}

	prepared2, err := backend.NewPrepared(
		storage.NewMemoryAccess(make([]byte, 64), false),
		backend.Info{Format: "ram", Source: backend.SourceRAM, Path: "ram:test"},
		nil,
		func() error {
			closes.Add(1)
			return nil
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	_, err = NewCore(prepared2, CoreConfig{ClaimCodeRW: "bad"})
	if err == nil {
		t.Fatal("expected claim parse failure")
	}
	if closes.Load() != 2 {
		t.Fatalf("prepared closes after claim failure = %d, want 2", closes.Load())
	}
}

func TestNewCoreRejectsBothAccessSourcesAndReleasesPrepared(t *testing.T) {
	var closes atomic.Int32
	prepared, err := backend.NewPrepared(
		storage.NewMemoryAccess(make([]byte, 64), false),
		backend.Info{Format: "ram", Source: backend.SourceRAM, Path: "ram:test"},
		nil,
		func() error {
			closes.Add(1)
			return nil
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	// Simulate an invalid handoff that provides both sources after Prepare.
	prepared.Access.IO = &faultNilByteIO{size: 64}
	_, err = NewCore(prepared, CoreConfig{ClaimCodeRW: newTestClaimCode(t)})
	if err == nil || !errors.Is(err, storage.ErrInvalidAccess) {
		t.Fatalf("both-sources handoff error = %v", err)
	}
	if closes.Load() != 1 {
		t.Fatalf("prepared closes = %d, want 1", closes.Load())
	}
}

func TestCoreCloseReportsSyncAndCloseErrorsOnce(t *testing.T) {
	var closes atomic.Int32
	prepared, err := backend.NewPrepared(
		storage.NewMemoryAccess(make([]byte, 64), false),
		backend.Info{Format: "ram", Source: backend.SourceRAM, Path: "ram:test"},
		func() error { return errors.New("injected sync error") },
		func() error {
			closes.Add(1)
			return errors.New("injected close error")
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	core, err := NewCore(prepared, CoreConfig{ClaimCodeRW: newTestClaimCode(t)})
	if err != nil {
		t.Fatal(err)
	}
	closeErr := core.Close()
	if closeErr == nil ||
		!containsAll(closeErr.Error(), "injected sync error", "injected close error") {
		t.Fatalf("close error = %v", closeErr)
	}
	if closes.Load() != 1 {
		t.Fatalf("close calls = %d, want 1", closes.Load())
	}
	if err := core.Close(); err == nil {
		t.Fatal("cached close error should be observable")
	}
	if closes.Load() != 1 {
		t.Fatalf("resource released more than once: %d", closes.Load())
	}
}

func containsAll(text string, parts ...string) bool {
	for _, part := range parts {
		if !strings.Contains(text, part) {
			return false
		}
	}
	return true
}

type faultNilByteIO struct {
	size uint64
}

func (f *faultNilByteIO) SizeBytes() uint64                    { return f.size }
func (f *faultNilByteIO) ReadAt(uint64, []byte) error          { return nil }
func (f *faultNilByteIO) WriteAt(uint64, []byte) error         { return nil }
func (f *faultNilByteIO) FillRange(uint64, uint64, byte) error { return nil }
func (f *faultNilByteIO) Flush() error                         { return nil }
