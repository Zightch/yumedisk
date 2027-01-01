//go:build (!linux && !windows) || (linux && !amd64 && !arm64) || (windows && !amd64)

package storer

import (
	"errors"
	"os"
	"path/filepath"
	"testing"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/imgplugin"
)

func TestStubPlatformRejectsPluginFormatButKeepsRawAndMemory(t *testing.T) {
	if imgplugin.PluginsSupported() {
		t.Fatal("expected plugin-unsupported platform")
	}
	claim, err := auth.GenerateClaimCode(config.DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	base := t.TempDir()

	pluginPath := filepath.Join(base, "disk.vdi")
	if err := os.WriteFile(pluginPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, format := range []string{"AUTO", "vdi"} {
		_, err := newCoreFromConfig(t, config.StorerConfig{
			Role:              config.StorerRoleWhole,
			StorageFilePath:   pluginPath,
			StorageFileFormat: format,
			ClaimCodeRW:       claim,
		})
		if !errors.Is(err, imgplugin.ErrPluginsUnsupported) {
			t.Fatalf("format %s error = %v, want ErrPluginsUnsupported", format, err)
		}
	}

	rawPath := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	rawCore, err := newCoreFromConfig(t, config.StorerConfig{
		Role:              config.StorerRoleWhole,
		StorageFilePath:   rawPath,
		StorageFileFormat: config.DefaultStorageFileFormat,
		ClaimCodeRW:       claim,
	})
	if err != nil {
		t.Fatalf("raw core on stub platform: %v", err)
	}
	_ = rawCore.Close()

	ramCore, err := newCoreFromConfig(t, config.StorerConfig{
		Role:        config.StorerRoleWhole,
		RamSizeMB:   1,
		ClaimCodeRW: claim,
	})
	if err != nil {
		t.Fatalf("memory core on stub platform: %v", err)
	}
	_ = ramCore.Close()
}
