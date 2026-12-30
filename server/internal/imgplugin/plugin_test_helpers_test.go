//go:build (linux && (amd64 || arm64)) || (windows && amd64)

package imgplugin

import (
	"os"
	"path/filepath"
	"testing"
)

func findRepoRoot(t *testing.T) string {
	t.Helper()
	dir, err := os.Getwd()
	if err != nil {
		t.Fatalf("getwd: %v", err)
	}
	for {
		if _, statErr := os.Stat(filepath.Join(dir, "mkfs", "include", "img", "img_plugin.h")); statErr == nil {
			return dir
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			t.Fatal("cannot locate repository root")
		}
		dir = parent
	}
}

func findTestPluginDir(t *testing.T) string {
	t.Helper()
	root := findRepoRoot(t)
	candidates := []string{
		filepath.Join(root, "build", "mkfs", "tests", "plugins"),
		filepath.Join(root, "build", "mkfs-mingw", "tests", "plugins"),
		filepath.Join(root, "build", "mkfs-msvc", "tests", "plugins"),
	}
	for _, directory := range candidates {
		if info, err := os.Stat(filepath.Join(directory, pluginFilename("mock"))); err == nil && info.Mode().IsRegular() {
			return directory
		}
	}
	t.Skip("mkfs test plugins are not built")
	return ""
}

func findFirstPartyPluginDir(t *testing.T) string {
	t.Helper()
	root := findRepoRoot(t)
	candidates := []string{
		filepath.Join(root, "build", "mkfs", "Release"),
		filepath.Join(root, "build", "mkfs-mingw", "Release"),
		filepath.Join(root, "build", "mkfs-msvc", "Release"),
		filepath.Join(root, "build", "mkfs"),
		filepath.Join(root, "build", "mkfs-mingw"),
		filepath.Join(root, "build", "mkfs-msvc"),
	}
	for _, directory := range candidates {
		ok := true
		for _, format := range []string{"qcow2", "vdi", "vmdk"} {
			info, err := os.Stat(filepath.Join(directory, pluginFilename(format)))
			if err != nil || !info.Mode().IsRegular() {
				ok = false
				break
			}
		}
		if ok {
			return directory
		}
	}
	t.Skip("mkfs first-party plugins are not built")
	return ""
}

func copyFile(t *testing.T, source, destination string) {
	t.Helper()
	data, err := os.ReadFile(source)
	if err != nil {
		t.Fatalf("read %s: %v", source, err)
	}
	if err := os.MkdirAll(filepath.Dir(destination), 0o755); err != nil {
		t.Fatalf("create destination directory: %v", err)
	}
	if err := os.WriteFile(destination, data, 0o644); err != nil {
		t.Fatalf("write %s: %v", destination, err)
	}
}

func copyTestPlugin(t *testing.T, sourceDir, sourceFormat, destinationDir, destinationFileName string) string {
	t.Helper()
	destination := filepath.Join(destinationDir, destinationFileName)
	copyFile(t, filepath.Join(sourceDir, pluginFilename(sourceFormat)), destination)
	return destination
}
