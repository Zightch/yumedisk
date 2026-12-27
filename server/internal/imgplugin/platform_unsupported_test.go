//go:build (!linux && !windows) || (linux && !amd64 && !arm64) || (windows && !amd64)

package imgplugin

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestUnsupportedPlatformStubKeepsRawAndRejectsPlugins(t *testing.T) {
	if PluginsSupported() {
		t.Fatal("expected plugin-unsupported stub platform")
	}
	dir := t.TempDir()
	rawPath := filepath.Join(dir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}

	opened, err := OpenFileFromDir(dir, rawPath, "", true, false, true)
	if err != nil {
		t.Fatalf("raw open should work without plugins: %v", err)
	}
	if opened.Format != BuiltinRawFormat {
		t.Fatalf("format = %q, want raw", opened.Format)
	}
	if err := opened.Backend.WriteAt(0, []byte("RAW")); err != nil {
		t.Fatalf("raw write: %v", err)
	}
	if err := opened.Backend.Close(); err != nil {
		t.Fatalf("raw close: %v", err)
	}

	pluginPath := filepath.Join(dir, "disk.vdi")
	if err := os.WriteFile(pluginPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}

	if _, err := OpenFileFromDir(dir, pluginPath, "", true, false, true); !errors.Is(err, ErrPluginsUnsupported) {
		t.Fatalf("auto plugin format error = %v, want ErrPluginsUnsupported", err)
	}
	if _, err := OpenFileFromDir(dir, pluginPath, "vdi", false, false, true); !errors.Is(err, ErrPluginsUnsupported) {
		t.Fatalf("explicit plugin format error = %v, want ErrPluginsUnsupported", err)
	}

	host := LoadFromDir(dir)
	defer host.Close()
	if len(host.Formats()) != 1 || host.Formats()[0].Name != BuiltinRawFormat {
		t.Fatalf("stub host formats = %+v, want only raw", host.Formats())
	}
}
