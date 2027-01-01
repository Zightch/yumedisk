package storer

import (
	"bytes"
	"context"
	"errors"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/imgplugin"
	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
)

var (
	pluginTestSetupOnce sync.Once
	pluginTestSetupErr  error
	pluginTestMKFSPath  string
)

func pluginSuffixForTest() string {
	if runtime.GOOS == "windows" {
		return ".dll"
	}
	return ".so"
}

func setupFirstPartyPluginsForStorerTest(t *testing.T) {
	t.Helper()
	pluginTestSetupOnce.Do(func() {
		if !imgplugin.PluginsSupported() {
			pluginTestSetupErr = errors.New("plugins unsupported")
			return
		}
		root, err := filepath.Abs(locateRepoRootNoTest())
		if err != nil {
			pluginTestSetupErr = err
			return
		}
		pluginDir := ""
		for _, candidate := range []string{
			filepath.Join(root, "build", "mkfs", "Release"),
			filepath.Join(root, "build", "mkfs-mingw", "Release"),
			filepath.Join(root, "build", "mkfs-msvc", "Release"),
			filepath.Join(root, "build", "mkfs"),
			filepath.Join(root, "build", "mkfs-mingw"),
			filepath.Join(root, "build", "mkfs-msvc"),
		} {
			ok := true
			for _, format := range []string{"qcow2", "vdi", "vmdk"} {
				info, statErr := os.Stat(filepath.Join(candidate, "yumedisk-img."+format+pluginSuffixForTest()))
				if statErr != nil || !info.Mode().IsRegular() {
					ok = false
					break
				}
			}
			if ok {
				pluginDir = candidate
				break
			}
		}
		if pluginDir == "" {
			pluginTestSetupErr = errors.New("first-party plugins not built")
			return
		}
		exeDir, err := imgplugin.ExecutableDir()
		if err != nil {
			pluginTestSetupErr = err
			return
		}
		for _, format := range []string{"qcow2", "vdi", "vmdk"} {
			source := filepath.Join(pluginDir, "yumedisk-img."+format+pluginSuffixForTest())
			data, readErr := os.ReadFile(source)
			if readErr != nil {
				pluginTestSetupErr = readErr
				return
			}
			destination := filepath.Join(exeDir, "yumedisk-img."+format+pluginSuffixForTest())
			if err := os.WriteFile(destination, data, 0o644); err != nil {
				pluginTestSetupErr = err
				return
			}
		}
		for _, candidate := range []string{
			filepath.Join(root, "build", "mkfs", "Release", "yumedisk-mkfs"+exeSuffix()),
			filepath.Join(root, "build", "mkfs-mingw", "Release", "yumedisk-mkfs"+exeSuffix()),
			filepath.Join(root, "build", "mkfs-msvc", "Release", "yumedisk-mkfs"+exeSuffix()),
			filepath.Join(root, "build", "mkfs", "yumedisk-mkfs"+exeSuffix()),
			filepath.Join(root, "build", "mkfs-mingw", "yumedisk-mkfs"+exeSuffix()),
			filepath.Join(root, "build", "mkfs-msvc", "yumedisk-mkfs"+exeSuffix()),
		} {
			if info, statErr := os.Stat(candidate); statErr == nil && info.Mode().IsRegular() {
				pluginTestMKFSPath = candidate
				break
			}
		}
		if pluginTestMKFSPath == "" {
			pluginTestSetupErr = errors.New("mkfs executable not built")
		}
	})
	if pluginTestSetupErr != nil {
		t.Skipf("plugin integration artifacts unavailable: %v", pluginTestSetupErr)
	}
}

func locateRepoRootNoTest() string {
	dir, _ := os.Getwd()
	for {
		if _, err := os.Stat(filepath.Join(dir, "mkfs", "include", "img", "img_plugin.h")); err == nil {
			return dir
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return dir
		}
		dir = parent
	}
}

func exeSuffix() string {
	if runtime.GOOS == "windows" {
		return ".exe"
	}
	return ""
}

func createPluginImage(t *testing.T, format string) (string, uint64) {
	t.Helper()
	const sizeMiB = 16
	path := filepath.Join(t.TempDir(), "disk."+format)
	cmd := exec.Command(
		pluginTestMKFSPath,
		"--file-system", "fat16",
		"--path", path,
		"--new", "16",
		"--format", format,
		"--yes",
	)
	output, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("mkfs %s image failed: %v\n%s", format, err, output)
	}
	info, err := os.Stat(path)
	if err != nil {
		t.Fatalf("stat created plugin image: %v", err)
	}
	if info.Size() == 0 {
		t.Fatalf("created %s image is empty", format)
	}
	return path, sizeMiB * 1024 * 1024
}

func newPluginCoreConfig(t *testing.T, imagePath, format string, rwClaim, roClaim string) config.StorerConfig {
	t.Helper()
	return config.StorerConfig{
		Role:              config.StorerRoleWhole,
		StorageFilePath:   imagePath,
		StorageFileFormat: format,
		StorageMmap:       true,
		ClaimCodeRW:       rwClaim,
		ClaimCodeRO:       roClaim,
		Whole: config.StorerWholeConfig{
			ListenAddr: "127.0.0.1:9736",
		},
		Storer: config.StorerRemoteConfig{
			GatewayAddr: config.DefaultStorerGatewayAddr,
		},
	}
}

func writeAndReadSession(t *testing.T, export *Export, offset uint64, payload []byte) {
	t.Helper()
	session, err := export.SessionService().Open(1)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	defer export.SessionService().Close(session.ID)
	if err := export.SessionService().Resume(session.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}
	if payload != nil {
		op, err := export.SessionService().BeginIO(session.ID, false)
		if err != nil {
			t.Fatalf("begin io write: %v", err)
		}
		writeErr := op.Write(context.Background(), offset, payload)
		op.Release()
		if writeErr != nil {
			t.Fatalf("session write: %v", writeErr)
		}
	}
	op, err := export.SessionService().BeginIO(session.ID, false)
	if err != nil {
		t.Fatalf("begin io read: %v", err)
	}
	data, readErr := op.Read(context.Background(), offset, uint32(len(payload)))
	op.Release()
	if readErr != nil {
		t.Fatalf("session read: %v", readErr)
	}
	if !bytes.Equal(data, payload) {
		t.Fatalf("session read = %x, want %x", data, payload)
	}
}

func TestNewCoreOpensPluginFormatsWithRestartAndReadOnlyExport(t *testing.T) {
	setupFirstPartyPluginsForStorerTest(t)

	for _, format := range []string{"vdi", "vmdk", "qcow2"} {
		format := format
		t.Run(format, func(t *testing.T) {
			imagePath, sizeBytes := createPluginImage(t, format)
			rwClaim, err := auth.GenerateClaimCode(config.DefaultClaimSecretLen)
			if err != nil {
				t.Fatal(err)
			}
			roClaim, err := auth.GenerateClaimCode(config.DefaultClaimSecretLen)
			if err != nil {
				t.Fatal(err)
			}

			cfg := newPluginCoreConfig(t, imagePath, config.DefaultStorageFileFormat, rwClaim, roClaim)
			core, err := newCoreFromConfig(t, cfg)
			if err != nil {
				t.Fatalf("NewCore auto format %s: %v", format, err)
			}
			if core.prepared.MmapActive {
				_ = core.Close()
				t.Fatal("plugin format backend must not use mmap")
			}
			if core.prepared.ReadOnly() {
				_ = core.Close()
				t.Fatal("plugin format backend should open read-write")
			}
			rwExport, ok := core.Export(ExportIDRW)
			if !ok {
				t.Fatal("missing rw export")
			}
			roExport, ok := core.Export(ExportIDRO)
			if !ok {
				t.Fatal("missing ro export")
			}
			if rwExport.Metadata().DiskSizeBytes != sizeBytes || roExport.Metadata().DiskSizeBytes != sizeBytes {
				_ = core.Close()
				t.Fatalf("disk size = %d/%d, want %d", rwExport.Metadata().DiskSizeBytes, roExport.Metadata().DiskSizeBytes, sizeBytes)
			}
			if !roExport.ReadOnly() || rwExport.ReadOnly() {
				_ = core.Close()
				t.Fatal("unexpected export read-only flags")
			}

			offset := uint64(1 << 20)
			payload := []byte("PLUGIN-FORMAT-" + format)
			writeAndReadSession(t, rwExport, offset, payload)

			// RO export reads the same shared plugin backend but rejects writes by protocol metadata.
			roSession, err := roExport.SessionService().Open(2)
			if err != nil {
				_ = core.Close()
				t.Fatal(err)
			}
			if err := roExport.SessionService().Resume(roSession.ID); err != nil {
				_ = core.Close()
				t.Fatal(err)
			}
			op, err := roExport.SessionService().BeginIO(roSession.ID, false)
			if err != nil {
				_ = core.Close()
				t.Fatal(err)
			}
			readData, readErr := op.Read(context.Background(), offset, uint32(len(payload)))
			op.Release()
			if readErr != nil || !bytes.Equal(readData, payload) {
				_ = core.Close()
				t.Fatalf("ro read = %x, %v", readData, readErr)
			}
			writeOp, err := roExport.SessionService().BeginIO(roSession.ID, false)
			if err != nil {
				_ = core.Close()
				t.Fatal(err)
			}
			roWriteErr := writeOp.Write(context.Background(), offset, []byte("NO"))
			writeOp.Release()
			if !errors.Is(roWriteErr, serversession.ErrReadOnly) {
				_ = core.Close()
				t.Fatalf("ro write error = %v, want ErrReadOnly", roWriteErr)
			}
			roExport.SessionService().Close(roSession.ID)

			if err := core.Close(); err != nil {
				t.Fatalf("close core: %v", err)
			}

			// Restart with explicit uppercase format; extension is ignored.
			explicitCfg := cfg
			explicitCfg.StorageFileFormat = strings.ToUpper(format)
			restarted, err := newCoreFromConfig(t, explicitCfg)
			if err != nil {
				t.Fatalf("restart core explicit %s: %v", format, err)
			}
			restartedRW, ok := restarted.Export(ExportIDRW)
			if !ok {
				_ = restarted.Close()
				t.Fatal("missing restarted rw export")
			}
			writeAndReadSession(t, restartedRW, offset, payload)
			if err := restarted.Close(); err != nil {
				t.Fatalf("close restarted core: %v", err)
			}
		})
	}
}

func TestNewCoreFailsWithoutCreatingMissingPluginStorageFile(t *testing.T) {
	setupFirstPartyPluginsForStorerTest(t)

	claim, err := auth.GenerateClaimCode(config.DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	base := t.TempDir()
	missingParent := filepath.Join(base, "missing", "disk.vdi")
	if _, err := newCoreFromConfig(t, newPluginCoreConfig(t, missingParent, "AUTO", claim, "")); err == nil {
		t.Fatal("missing parent directory should fail startup")
	}
	if _, statErr := os.Stat(filepath.Join(base, "missing")); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatalf("missing parent directory was created: %v", statErr)
	}

	missingFile := filepath.Join(base, "missing.vdi")
	if _, err := newCoreFromConfig(t, newPluginCoreConfig(t, missingFile, "AUTO", claim, "")); err == nil {
		t.Fatal("missing image file should fail startup")
	}
	if _, statErr := os.Stat(missingFile); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatalf("missing plugin image file was created: %v", statErr)
	}

	unknownPath := filepath.Join(base, "disk.unknown")
	original := make([]byte, 4096)
	if err := os.WriteFile(unknownPath, original, 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := newCoreFromConfig(t, newPluginCoreConfig(t, unknownPath, "AUTO", claim, "")); !errors.Is(err, imgplugin.ErrNoMatchingFormat) {
		t.Fatalf("unknown extension error = %v, want ErrNoMatchingFormat", err)
	}
	after, err := os.ReadFile(unknownPath)
	if err != nil || !bytes.Equal(after, original) {
		t.Fatalf("unknown extension file was modified: %v", err)
	}

	explicitPath := filepath.Join(base, "disk.data")
	if err := os.WriteFile(explicitPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := newCoreFromConfig(t, newPluginCoreConfig(t, explicitPath, "nosuchformat", claim, "")); !errors.Is(err, imgplugin.ErrPluginNotFound) {
		t.Fatalf("explicit missing plugin error = %v, want ErrPluginNotFound", err)
	}

	emptyRaw := filepath.Join(base, "empty.img")
	if err := os.WriteFile(emptyRaw, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := newCoreFromConfig(t, newPluginCoreConfig(t, emptyRaw, "raw", claim, "")); !errors.Is(err, ErrEmptyStorageBackend) {
		t.Fatalf("empty raw backend error = %v, want ErrEmptyStorageBackend", err)
	}

	// Memory disks ignore storage_file_format entirely.
	ramCore, err := newCoreFromConfig(t, config.StorerConfig{
		Role:              config.StorerRoleWhole,
		RamSizeMB:         1,
		StorageFileFormat: "not a valid format",
		ClaimCodeRW:       claim,
	})
	if err != nil {
		t.Fatalf("ram core with ignored format field: %v", err)
	}
	_ = ramCore.Close()
}

func TestWholeRuntimeServesPluginFormatImage(t *testing.T) {
	setupFirstPartyPluginsForStorerTest(t)

	for _, format := range []string{"vdi", "vmdk", "qcow2"} {
		format := format
		t.Run(format, func(t *testing.T) {
			imagePath, _ := createPluginImage(t, format)
			claimCode, err := auth.GenerateClaimCode(64)
			if err != nil {
				t.Fatal(err)
			}
			material, err := auth.ParseClaimCode(claimCode)
			if err != nil {
				t.Fatal(err)
			}
			cfg := config.StorerConfig{
				Role:              config.StorerRoleWhole,
				StorageFilePath:   imagePath,
				StorageFileFormat: config.DefaultStorageFileFormat,
				StorageMmap:       true,
				ClaimCodeRW:       claimCode,
				Whole:             config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
				Storer:            config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
			}

			offset := uint64(2 << 20)
			payload := []byte("WHOLE-" + format)
			runWholePluginExchange(t, cfg, material, offset, payload, payload)
			// Restart the whole runtime and read the committed data back.
			runWholePluginExchange(t, cfg, material, offset, nil, payload)
		})
	}
}

func runWholePluginExchange(t *testing.T, cfg config.StorerConfig, material auth.Material, offset uint64, writePayload, expectPayload []byte) {
	t.Helper()
	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new whole runtime: %v", err)
	}
	defer func() { _ = runtime.Close() }()

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- runtime.Run(ctx) }()
	waitForTCP(t, cfg.Whole.ListenAddr)

	conn, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial whole: %v", err)
	}
	defer conn.Close()
	conn = mustHello(t, conn)
	requestID := uint64(1)
	authID := authenticateConnection(t, conn, material, &requestID)
	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status = %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	requestID++
	resumeTestSession(t, conn, sessionID, &requestID)

	if writePayload != nil {
		body := append(proto.BuildReadWriteBody(offset, uint32(len(writePayload))), writePayload...)
		writeResp := mustRoundTrip(t, conn, buildRequest(proto.OpWriteAt, requestID, sessionID, body))
		if header := mustParseHeader(t, writeResp); header.StatusCode != proto.StatusOK {
			t.Fatalf("write status = %d", header.StatusCode)
		}
		requestID++
	}
	readResp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(offset, uint32(len(expectPayload)))))
	readHeader := mustParseHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("read status = %d", readHeader.StatusCode)
	}
	if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody(expectPayload)) {
		t.Fatalf("read payload = %x, want %x", readResp[proto.HeaderSize:], proto.BuildReadResponseBody(expectPayload))
	}

	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("whole runtime exited: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("whole runtime did not stop")
	}
}
