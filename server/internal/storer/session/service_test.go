package storersession

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"

	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
)

func TestReadAndWriteKeepSessionOpen(t *testing.T) {
	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(4096); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	desc, err := service.Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := service.Resume(desc.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}

	if err := writeSession(service, desc.ID, 0, []byte("ABCD")); err != nil {
		t.Fatalf("write: %v", err)
	}
	if _, err := readSession(service, desc.ID, 0, 4); err != nil {
		t.Fatalf("read: %v", err)
	}

	record, ok := service.Manager().Get(desc.ID)
	if !ok {
		t.Fatalf("session missing after read/write")
	}
	if record.Connection != 1 {
		t.Fatalf("unexpected session connection: %d", record.Connection)
	}
}

func TestWriteContextRunsCommitHookBeforeReturningCancellation(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(4096); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	desc, err := service.Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := service.Resume(desc.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	hookCalled := make(chan struct{})
	service.SetWriteCommittedHook(func(record serversession.Record) {
		if record.ID != desc.ID {
			t.Errorf("commit hook received session %d, want %d", record.ID, desc.ID)
		}
		close(hookCalled)
		cancel()
	})

	op, err := service.BeginIO(desc.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	defer op.Release()
	if err := op.Write(ctx, 16, []byte("YUME")); !errors.Is(err, context.Canceled) {
		t.Fatalf("expected cancellation after committed write, got %v", err)
	}
	select {
	case <-hookCalled:
	default:
		t.Fatal("write commit hook did not run before cancellation was returned")
	}

	updated, err := os.ReadFile(storagePath)
	if err != nil {
		t.Fatalf("read committed storage: %v", err)
	}
	if string(updated[16:20]) != "YUME" {
		t.Fatalf("committed data mismatch: %q", string(updated[16:20]))
	}
}

func TestCloseMakesSessionUnavailable(t *testing.T) {
	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(4096); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	desc, err := service.Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}

	service.Close(desc.ID)

	if _, err := readSession(service, desc.ID, 0, 4); err != serversession.ErrSessionUnavailable {
		t.Fatalf("expected session unavailable after close, got %v", err)
	}
	if _, err := service.Open(2); err != nil {
		t.Fatalf("expected reopen to succeed after immediate close, got %v", err)
	}
}

func TestOpenRejectsWhileSessionIsLive(t *testing.T) {
	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(4096); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	first, err := service.Open(1)
	if err != nil {
		t.Fatalf("open first session: %v", err)
	}
	if first.ID == 0 {
		t.Fatal("expected non-zero session id")
	}

	_, err = service.Open(2)
	if err != serversession.ErrSessionOpenRejected {
		t.Fatalf("expected session open rejected, got %v", err)
	}
}

func TestServiceCloseKeepsWriterSlotOccupiedUntilInflightIODrains(t *testing.T) {
	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(4096); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	desc, err := service.Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := service.Resume(desc.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}

	record, lease, err := service.Manager().BeginIO(desc.ID, false)
	if err != nil {
		t.Fatalf("begin io: %v", err)
	}
	if record.Closing {
		t.Fatal("expected session to be live before close")
	}

	service.Close(desc.ID)

	closingRecord, ok := service.Manager().Get(desc.ID)
	if !ok {
		t.Fatal("expected closing session to remain registered until drain")
	}
	if !closingRecord.Closing {
		t.Fatal("expected session to be marked closing")
	}
	if _, err := service.Open(2); err != serversession.ErrSessionOpenRejected {
		t.Fatalf("expected open rejected during drain, got %v", err)
	}
	if _, err := readSession(service, desc.ID, 0, 4); err != serversession.ErrSessionUnavailable {
		t.Fatalf("expected new io rejected while closing, got %v", err)
	}

	lease.Release()

	if _, ok := service.Manager().Get(desc.ID); ok {
		t.Fatal("expected session to be removed after drain")
	}
	if _, err := service.Open(2); err != nil {
		t.Fatalf("expected reopen after drain to succeed, got %v", err)
	}
}

func TestServiceAllowsMaxRawIoBytesButRejectsLargerRead(t *testing.T) {
	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(128 * 1024); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	desc, err := service.Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := service.Resume(desc.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}

	if _, err := readSession(service, desc.ID, 0, proto.MaxDataPlaneRawBytes); err != nil {
		t.Fatalf("read at raw limit: %v", err)
	}
	if _, err := readSession(service, desc.ID, 0, proto.MaxDataPlaneRawBytes+1); err != serversession.ErrIOLimit {
		t.Fatalf("expected read above raw limit to fail with serversession.ErrIOLimit, got %v", err)
	}
}

func TestServiceAllowsMaxRawIoBytesButRejectsLargerWrite(t *testing.T) {
	tempDir := t.TempDir()
	storagePath := filepath.Join(tempDir, "disk.img")
	file, err := os.Create(storagePath)
	if err != nil {
		t.Fatalf("create storage file: %v", err)
	}
	if err := file.Truncate(128 * 1024); err != nil {
		_ = file.Close()
		t.Fatalf("truncate storage file: %v", err)
	}
	if err := file.Close(); err != nil {
		t.Fatalf("close storage file: %v", err)
	}

	storage, err := storage.Open(storagePath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	service := NewService(serversession.NewExclusiveManager(), storage, serversession.Metadata{
		DiskID:        "A1b2C3d4E5f6G7h8",
		DiskSizeBytes: storage.Size(),
		ReadOnly:      storage.ReadOnly(),
	})
	desc, err := service.Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := service.Resume(desc.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}

	if err := writeSession(service, desc.ID, 0, make([]byte, proto.MaxDataPlaneRawBytes)); err != nil {
		t.Fatalf("write at raw limit: %v", err)
	}
	if err := writeSession(service, desc.ID, 0, make([]byte, proto.MaxDataPlaneRawBytes+1)); err != serversession.ErrIOLimit {
		t.Fatalf("expected write above raw limit to fail with serversession.ErrIOLimit, got %v", err)
	}
}

func readSession(s *Service, id, off uint64, length uint32) ([]byte, error) {
	op, err := s.BeginIO(id, false)
	if err != nil {
		return nil, err
	}
	defer op.Release()
	return op.Read(context.Background(), off, length)
}
func writeSession(s *Service, id, off uint64, data []byte) error {
	op, err := s.BeginIO(id, false)
	if err != nil {
		return err
	}
	defer op.Release()
	return op.Write(context.Background(), off, data)
}
