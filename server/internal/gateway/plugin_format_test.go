package gateway

import (
	"bytes"
	"context"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/storer"
)

var (
	gatewayPluginSetupOnce sync.Once
	gatewayPluginSetupErr  error
	gatewayMKFSPath        string
)

func gatewayPluginSuffix() string {
	if runtime.GOOS == "windows" {
		return ".dll"
	}
	return ".so"
}

func gatewayExeSuffix() string {
	if runtime.GOOS == "windows" {
		return ".exe"
	}
	return ""
}

func setupGatewayPluginArtifacts(t *testing.T) {
	t.Helper()
	gatewayPluginSetupOnce.Do(func() {
		dir, err := os.Getwd()
		if err != nil {
			gatewayPluginSetupErr = err
			return
		}
		root := ""
		for {
			if _, statErr := os.Stat(filepath.Join(dir, "mkfs", "include", "img", "img_plugin.h")); statErr == nil {
				root = dir
				break
			}
			parent := filepath.Dir(dir)
			if parent == dir {
				break
			}
			dir = parent
		}
		if root == "" {
			gatewayPluginSetupErr = os.ErrNotExist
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
				info, statErr := os.Stat(filepath.Join(candidate, "yumedisk-img."+format+gatewayPluginSuffix()))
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
			gatewayPluginSetupErr = os.ErrNotExist
			return
		}
		exePath, err := os.Executable()
		if err != nil {
			gatewayPluginSetupErr = err
			return
		}
		exeDir := filepath.Dir(exePath)
		for _, format := range []string{"qcow2", "vdi", "vmdk"} {
			data, readErr := os.ReadFile(filepath.Join(pluginDir, "yumedisk-img."+format+gatewayPluginSuffix()))
			if readErr != nil {
				gatewayPluginSetupErr = readErr
				return
			}
			if err := os.WriteFile(filepath.Join(exeDir, "yumedisk-img."+format+gatewayPluginSuffix()), data, 0o644); err != nil {
				gatewayPluginSetupErr = err
				return
			}
		}
		for _, candidate := range []string{
			filepath.Join(root, "build", "mkfs", "Release", "yumedisk-mkfs"+gatewayExeSuffix()),
			filepath.Join(root, "build", "mkfs-mingw", "Release", "yumedisk-mkfs"+gatewayExeSuffix()),
			filepath.Join(root, "build", "mkfs-msvc", "Release", "yumedisk-mkfs"+gatewayExeSuffix()),
			filepath.Join(root, "build", "mkfs", "yumedisk-mkfs"+gatewayExeSuffix()),
			filepath.Join(root, "build", "mkfs-mingw", "yumedisk-mkfs"+gatewayExeSuffix()),
			filepath.Join(root, "build", "mkfs-msvc", "yumedisk-mkfs"+gatewayExeSuffix()),
		} {
			if info, statErr := os.Stat(candidate); statErr == nil && info.Mode().IsRegular() {
				gatewayMKFSPath = candidate
				break
			}
		}
		if gatewayMKFSPath == "" {
			gatewayPluginSetupErr = os.ErrNotExist
		}
	})
	if gatewayPluginSetupErr != nil {
		t.Skipf("plugin integration artifacts unavailable: %v", gatewayPluginSetupErr)
	}
}

func createGatewayPluginImage(t *testing.T, format string) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "disk."+format)
	cmd := exec.Command(
		gatewayMKFSPath,
		"--file-system", "fat16",
		"--path", path,
		"--new", "16",
		"--format", format,
		"--yes",
	)
	output, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("mkfs %s failed: %v\n%s", format, err, output)
	}
	return path
}

func TestGatewayAndStorerServePluginFormatImages(t *testing.T) {
	setupGatewayPluginArtifacts(t)

	for _, format := range []string{"vdi", "vmdk", "qcow2"} {
		format := format
		t.Run(format, func(t *testing.T) {
			imagePath := createGatewayPluginImage(t, format)
			claimCode, err := auth.GenerateClaimCode(64)
			if err != nil {
				t.Fatal(err)
			}
			material, err := auth.ParseClaimCode(claimCode)
			if err != nil {
				t.Fatal(err)
			}

			clientAddr := reserveGatewayAddr(t)
			storerListenAddr := reserveGatewayAddr(t)
			gatewayToken := "plugin-gateway-token"
			gatewayRuntime, storerTLS, err := newGatewayRuntimeForIntegration(t, config.GatewayConfig{
				Client: config.GatewayClientConfig{ListenAddr: clientAddr},
				Storer: config.GatewayStorerConfig{
					ListenAddr:   storerListenAddr,
					GatewayToken: gatewayToken,
				},
			})
			if err != nil {
				t.Fatalf("new gateway runtime: %v", err)
			}
			storerRuntime, err := storer.NewRoleRuntimeWithTLS(config.StorerConfig{
				Role:              config.StorerRoleStorer,
				StorageFilePath:   imagePath,
				StorageFileFormat: config.DefaultStorageFileFormat,
				StorageMmap:       true,
				ClaimCodeRW:       claimCode,
				Whole:             config.StorerWholeConfig{ListenAddr: config.DefaultWholeListenAddr},
				Storer: config.StorerRemoteConfig{
					GatewayAddr:  storerListenAddr,
					GatewayToken: gatewayToken,
					TLSEnabled:   true,
				},
			}, nil, storerTLS)
			if err != nil {
				t.Fatalf("new storer runtime for %s: %v", format, err)
			}
			t.Cleanup(func() { _ = storerRuntime.Close() })

			ctx, cancel := context.WithCancel(context.Background())
			defer cancel()
			gatewayDone := make(chan error, 1)
			go func() { gatewayDone <- gatewayRuntime.Run(ctx) }()
			waitForGatewayAddr(t, clientAddr)
			waitForGatewayAddr(t, storerListenAddr)
			storerDone := make(chan error, 1)
			go func() { storerDone <- storerRuntime.Run(ctx) }()
			waitForRoute(t, gatewayRuntime, material.DiskID)

			conn, err := net.Dial("tcp", clientAddr)
			if err != nil {
				t.Fatalf("dial gateway: %v", err)
			}
			defer conn.Close()
			conn = mustGatewayHello(t, conn)
			requestID := uint64(1)
			authID := authenticateGatewayConnection(t, conn, material, &requestID)
			openHeader := mustGatewayHeader(t, openGatewaySession(t, conn, requestID, authID))
			sessionID := openHeader.SessionID
			requestID++
			resumeGatewaySession(t, conn, sessionID, &requestID)

			offset := uint64(3 << 20)
			payload := []byte("GATEWAY-" + format)
			writeBody := append(proto.BuildReadWriteBody(offset, uint32(len(payload))), payload...)
			writeResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpWriteAt, requestID, sessionID, writeBody))
			if header := mustGatewayHeader(t, writeResp); header.StatusCode != proto.StatusOK {
				t.Fatalf("write status = %d", header.StatusCode)
			}
			requestID++
			readResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(offset, uint32(len(payload)))))
			readHeader := mustGatewayHeader(t, readResp)
			if readHeader.StatusCode != proto.StatusOK {
				t.Fatalf("read status = %d", readHeader.StatusCode)
			}
			if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody(payload)) {
				t.Fatalf("read payload = %x, want %x", readResp[proto.HeaderSize:], proto.BuildReadResponseBody(payload))
			}

			cancel()
			awaitGatewayPluginStop(t, gatewayDone, "gateway")
			awaitGatewayPluginStop(t, storerDone, "storer")
		})
	}
}

func awaitGatewayPluginStop(t *testing.T, done <-chan error, name string) {
	t.Helper()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("%s exited with error: %v", name, err)
		}
	case <-time.After(3 * time.Second):
		t.Fatalf("%s did not stop", name)
	}
}

func TestGatewayStorerRoleFailsOnMissingPluginStorageFile(t *testing.T) {
	setupGatewayPluginArtifacts(t)

	claimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatal(err)
	}
	missing := filepath.Join(t.TempDir(), "missing.vdi")
	_, err = storer.NewRoleRuntimeWithTLS(config.StorerConfig{
		Role:              config.StorerRoleStorer,
		StorageFilePath:   missing,
		StorageFileFormat: config.DefaultStorageFileFormat,
		ClaimCodeRW:       claimCode,
		Storer: config.StorerRemoteConfig{
			GatewayAddr:  "127.0.0.1:9836",
			GatewayToken: "token",
		},
	}, nil, nil)
	if err == nil {
		t.Fatal("missing plugin storage file should fail startup")
	}
	if _, statErr := os.Stat(missing); !os.IsNotExist(statErr) {
		t.Fatalf("missing plugin storage file was created: %v", statErr)
	}
}
