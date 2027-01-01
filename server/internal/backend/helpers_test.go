package backend

import (
	"net"
	"os"
	"path/filepath"
	"runtime"
	"testing"

	"yumedisk/server/internal/imgplugin"
	"yumedisk/server/internal/storage"
)

func newPreparedStore(prepared *Prepared) (*storage.Store, error) {
	return storage.NewStore(prepared.Access)
}

func errNoMatching() error     { return imgplugin.ErrNoMatchingFormat }
func errPluginNotFound() error { return imgplugin.ErrPluginNotFound }
func errReadOnly() error       { return storage.ErrReadOnly }

func backendPluginSuffix() string {
	if runtime.GOOS == "windows" {
		return ".dll"
	}
	return ".so"
}

func backendTestPluginDir(t *testing.T) string {
	t.Helper()
	dir, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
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
		t.Fatal("cannot locate repository root")
	}
	for _, candidate := range []string{
		filepath.Join(root, "build", "mkfs", "tests", "plugins"),
		filepath.Join(root, "build", "mkfs-mingw", "tests", "plugins"),
		filepath.Join(root, "build", "mkfs-msvc", "tests", "plugins"),
	} {
		info, statErr := os.Stat(filepath.Join(candidate, "yumedisk-img.mock"+backendPluginSuffix()))
		if statErr == nil && info.Mode().IsRegular() {
			return candidate
		}
	}
	t.Fatal("mkfs test plugins are not built")
	return ""
}

func copyPlugin(t *testing.T, sourceDir, format, destinationDir, destinationName string) string {
	t.Helper()
	source := filepath.Join(sourceDir, "yumedisk-img."+format+backendPluginSuffix())
	data, err := os.ReadFile(source)
	if err != nil {
		t.Fatalf("read plugin %s: %v", source, err)
	}
	destination := filepath.Join(destinationDir, destinationName)
	if err := os.WriteFile(destination, data, 0o644); err != nil {
		t.Fatalf("write plugin %s: %v", destination, err)
	}
	return destination
}

func readFileString(t *testing.T, path string) string {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read %s: %v", path, err)
	}
	return string(data)
}

func occupyLocalAddr(t *testing.T) (net.Listener, string) {
	t.Helper()
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	return listener, listener.Addr().String()
}
