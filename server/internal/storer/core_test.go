package storer

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/config"
)

func TestNewCoreBuildsRWExportOnly(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	claimCodeRW, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}
	materialRW, err := auth.ParseClaimCode(claimCodeRW)
	if err != nil {
		t.Fatalf("parse claim_code_rw: %v", err)
	}

	core, err := newCoreFromConfig(t, config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     claimCodeRW,
		Whole: config.StorerWholeConfig{
			ListenAddr: "127.0.0.1:9736",
		},
		Storer: config.StorerRemoteConfig{
			GatewayAddr: config.DefaultStorerGatewayAddr,
		},
	})
	if err != nil {
		t.Fatalf("NewCore returned error: %v", err)
	}
	t.Cleanup(func() { _ = core.Close() })

	if got := core.ExportIDs(); len(got) != 1 || got[0] != ExportIDRW {
		t.Fatalf("unexpected export ids: %+v", got)
	}
	rwExport, ok := core.Export(ExportIDRW)
	if !ok {
		t.Fatal("expected rw export")
	}
	if rwExport.DiskID() != materialRW.DiskID {
		t.Fatalf("disk id mismatch: got %q want %q", rwExport.DiskID(), materialRW.DiskID)
	}
	if rwExport.ReadOnly() {
		t.Fatal("rw export should not be read only")
	}
	if info := rwExport.GatewayRegisterInfo("gateway-token"); info.AuthVerifier != materialRW.AuthVerifier {
		t.Fatal("auth verifier mismatch")
	}
	if core.StoragePath() != rawPath {
		t.Fatalf("storage path mismatch: got %q want %q", core.StoragePath(), rawPath)
	}
	if rwExport.SessionService() == nil {
		t.Fatal("expected rw session service")
	}
	if _, ok := core.Export(ExportIDRO); ok {
		t.Fatal("unexpected ro export")
	}
}

func TestNewCoreBuildsRWAndROExportsOnSharedStorage(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	claimCodeRW, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}
	claimCodeRO, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim_code_ro: %v", err)
	}
	materialRW, err := auth.ParseClaimCode(claimCodeRW)
	if err != nil {
		t.Fatalf("parse claim_code_rw: %v", err)
	}
	materialRO, err := auth.ParseClaimCode(claimCodeRO)
	if err != nil {
		t.Fatalf("parse claim_code_ro: %v", err)
	}

	core, err := newCoreFromConfig(t, config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     claimCodeRW,
		ClaimCodeRO:     claimCodeRO,
		Whole: config.StorerWholeConfig{
			ListenAddr: "127.0.0.1:9736",
		},
		Storer: config.StorerRemoteConfig{
			GatewayAddr: config.DefaultStorerGatewayAddr,
		},
	})
	if err != nil {
		t.Fatalf("NewCore returned error: %v", err)
	}
	t.Cleanup(func() { _ = core.Close() })

	if got := core.ExportIDs(); len(got) != 2 || got[0] != ExportIDRW || got[1] != ExportIDRO {
		t.Fatalf("unexpected export ids: %+v", got)
	}
	rwExport, ok := core.Export(ExportIDRW)
	if !ok {
		t.Fatal("expected rw export")
	}
	roExport, ok := core.Export(ExportIDRO)
	if !ok {
		t.Fatal("expected ro export")
	}
	if rwExport.storage != roExport.storage {
		t.Fatal("expected rw and ro exports to share storage")
	}
	if rwExport.DiskID() != materialRW.DiskID {
		t.Fatalf("unexpected rw disk id: %q", rwExport.DiskID())
	}
	if roExport.DiskID() != materialRO.DiskID {
		t.Fatalf("unexpected ro disk id: %q", roExport.DiskID())
	}
	if rwExport.ReadOnly() {
		t.Fatal("rw export should not be read only")
	}
	if !roExport.ReadOnly() {
		t.Fatal("ro export should be read only")
	}
	if rwExport.Metadata().DiskSizeBytes != roExport.Metadata().DiskSizeBytes {
		t.Fatal("expected shared disk size metadata")
	}
	if rwExport.SessionService() == nil || roExport.SessionService() == nil {
		t.Fatal("expected both session services")
	}
}

func TestNewCoreRejectsZeroSizedStorageBackend(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, nil, 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	claimCodeRW, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}

	_, err = newCoreFromConfig(t, config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     claimCodeRW,
		Whole: config.StorerWholeConfig{
			ListenAddr: "127.0.0.1:9736",
		},
		Storer: config.StorerRemoteConfig{
			GatewayAddr: config.DefaultStorerGatewayAddr,
		},
	})
	if !errors.Is(err, ErrEmptyStorageBackend) {
		t.Fatalf("expected ErrEmptyStorageBackend, got %v", err)
	}
}

func TestRWWriteDoesNotWaitForBlockedRODataChangedNotifier(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}
	claimCodeRW, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate rw claim code: %v", err)
	}
	claimCodeRO, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate ro claim code: %v", err)
	}

	core, err := newCoreFromConfig(t, config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     claimCodeRW,
		ClaimCodeRO:     claimCodeRO,
		Whole: config.StorerWholeConfig{
			ListenAddr: "127.0.0.1:9736",
		},
		Storer: config.StorerRemoteConfig{
			GatewayAddr: config.DefaultStorerGatewayAddr,
		},
	})
	if err != nil {
		t.Fatalf("NewCore returned error: %v", err)
	}

	notifier := &blockingDataChangedNotifier{
		entered: make(chan struct{}),
		release: make(chan struct{}),
	}
	core.SetDataChangedNotifier(notifier)
	defer func() {
		close(notifier.release)
		_ = core.Close()
	}()

	rwExport, ok := core.Export(ExportIDRW)
	if !ok {
		t.Fatal("missing rw export")
	}
	roExport, ok := core.Export(ExportIDRO)
	if !ok {
		t.Fatal("missing ro export")
	}
	rwSession, err := rwExport.SessionService().Open(1)
	if err != nil {
		t.Fatalf("open rw session: %v", err)
	}
	if err := rwExport.SessionService().Resume(rwSession.ID); err != nil {
		t.Fatalf("resume rw session: %v", err)
	}
	roSession, err := roExport.SessionService().Open(2)
	if err != nil {
		t.Fatalf("open ro session: %v", err)
	}
	if err := roExport.SessionService().Resume(roSession.ID); err != nil {
		t.Fatalf("resume ro session: %v", err)
	}

	writeDone := make(chan error, 1)
	go func() {
		op, err := rwExport.SessionService().BeginIO(rwSession.ID, false)
		if err != nil {
			writeDone <- err
			return
		}
		defer op.Release()
		writeDone <- op.Write(context.Background(), 0, []byte("YUME"))
	}()
	select {
	case err := <-writeDone:
		if err != nil {
			t.Fatalf("rw write: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("rw write waited for RO data-changed notifier")
	}
	select {
	case <-notifier.entered:
	case <-time.After(time.Second):
		t.Fatal("RO data-changed notifier did not receive committed write")
	}
}

type blockingDataChangedNotifier struct {
	entered chan struct{}
	release chan struct{}
	once    sync.Once
}

func (n *blockingDataChangedNotifier) NotifySessionDataChanged(uint64) {
	n.once.Do(func() { close(n.entered) })
	<-n.release
}

func TestNewCoreUsesMemoryBackend(t *testing.T) {
	t.Parallel()

	claimCode, err := auth.GenerateClaimCode(config.DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	core, err := newCoreFromConfig(t, config.StorerConfig{
		Role:        config.StorerRoleWhole,
		RamSizeMB:   1,
		ClaimCodeRW: claimCode,
	})
	if err != nil {
		t.Fatalf("new core: %v", err)
	}
	defer core.Close()

	if core.StoragePath() != "ram:1MB" {
		t.Fatalf("storage path = %q, want ram:1MB", core.StoragePath())
	}
	export, ok := core.Export(ExportIDRW)
	if !ok {
		t.Fatal("expected rw export")
	}
	session, err := export.SessionService().Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := export.SessionService().Resume(session.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}
	op, err := export.SessionService().BeginIO(session.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	err = op.Write(t.Context(), 0, []byte("RAM"))
	op.Release()
	if err != nil {
		t.Fatal(err)
	}
	op, err = export.SessionService().BeginIO(session.ID, false)
	if err != nil {
		t.Fatal(err)
	}
	defer op.Release()
	buffer, err := op.Read(t.Context(), 0, 3)
	if err != nil {
		t.Fatalf("read: %v", err)
	}
	if string(buffer) != "RAM" {
		t.Fatalf("read = %q, want RAM", buffer)
	}
}
