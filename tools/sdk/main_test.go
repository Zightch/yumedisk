package main

import (
	"archive/tar"
	"archive/zip"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

func writeFixture(t *testing.T, root, rel, content string) {
	t.Helper()
	p := filepath.Join(root, filepath.FromSlash(rel))
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
}

func readZipEntries(t *testing.T, path string) map[string]struct {
	data []byte
	mode os.FileMode
	mod  time.Time
} {
	t.Helper()
	zr, err := zip.OpenReader(path)
	if err != nil {
		t.Fatal(err)
	}
	defer zr.Close()
	out := map[string]struct {
		data []byte
		mode os.FileMode
		mod  time.Time
	}{}
	for _, f := range zr.File {
		rc, err := f.Open()
		if err != nil {
			t.Fatal(err)
		}
		var buf bytes.Buffer
		if _, err := buf.ReadFrom(rc); err != nil {
			t.Fatal(err)
		}
		_ = rc.Close()
		out[f.Name] = struct {
			data []byte
			mode os.FileMode
			mod  time.Time
		}{data: buf.Bytes(), mode: f.Mode(), mod: f.Modified}
	}
	return out
}

func TestParseTargets(t *testing.T) {
	all, err := parseTargets(targetNames())
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(all, targets) || targetNames() != "ak,img-windows,img-linux-amd64,img-linux-arm64" {
		t.Fatalf("unexpected default targets: %v", all)
	}
	got, err := parseTargets(" img-linux, img-linux-amd64,ak,ak ")
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(got, []target{targets[2], targets[0]}) {
		t.Fatalf("unexpected alias/dedupe targets: %v", got)
	}
	if _, err := parseTargets("img-windows,byteio"); err == nil {
		t.Fatal("standalone byteio target must be rejected")
	}
	if _, err := parseTargets(" , "); err == nil {
		t.Fatal("empty targets must fail")
	}
}

func TestLinuxArchive(t *testing.T) {
	p := packageBuilder{meta: manifest{Archive: "linux.tar.gz"}, Files: map[string]packageFile{}}
	if err := p.add("host/linux-arm64/tool", []byte("host"), 0755); err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	if err := p.archive(dir); err != nil {
		t.Fatal(err)
	}
	f, err := os.Open(filepath.Join(dir, p.meta.Archive))
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	gz, err := gzip.NewReader(f)
	if err != nil {
		t.Fatal(err)
	}
	defer gz.Close()
	tr := tar.NewReader(gz)
	for i, want := range []string{"host/linux-arm64/tool", "manifest.json", "SHA256SUMS"} {
		h, err := tr.Next()
		if err != nil {
			t.Fatal(err)
		}
		if h.Name != want || !h.ModTime.Equal(fixedModTime) || (h.Mode&0111 != 0) != (i == 0) {
			t.Fatal(h)
		}
	}
	if _, err := tr.Next(); err != io.EOF {
		t.Fatal(err)
	}
}

func TestPublishPreflight(t *testing.T) {
	b := build{work: t.TempDir(), out: t.TempDir()}
	writeFixture(t, b.out, "first.zip", "old")
	writeFixture(t, b.out, "second.zip/keep", "old")
	for _, name := range []string{"first.zip", "second.zip"} {
		writeFixture(t, b.work, name, "new")
	}
	if b.publish([]string{"first.zip", "second.zip"}) == nil {
		t.Fatal("overwrote directory")
	}
	if data, err := os.ReadFile(filepath.Join(b.out, "first.zip")); err != nil || string(data) != "old" {
		t.Fatal("lost old package", err)
	}
}

func TestVersionSources(t *testing.T) {
	root := t.TempDir()
	const component = "windows/shared/yumedisk_proto.h"
	const client = "windows/tauri-client/src/entities/appInfo/model.ts"
	writeFixture(t, root, component, "#define YUMEDISK_COMPONENT_VERSION_BE YUMEDISK_VERSION_BE(4U, 3, 2, 1)")
	writeFixture(t, root, client, `export const CLIENT_VERSION = "test.8";`)
	writeFixture(t, root, "abi.h", "#define VERSION 31u\n")
	if v, err := readComponentVersion(root); err != nil || v != "4.3.2.1" {
		t.Fatal(v, err)
	}
	if v, err := readClientVersion(root); err != nil || v != "test.8" {
		t.Fatal(v, err)
	}
	if v, err := readABI(root, "abi.h", "VERSION"); err != nil || v != 31 {
		t.Fatal(v, err)
	}
	writeFixture(t, root, component, "#define YUMEDISK_COMPONENT_VERSION_BE YUMEDISK_VERSION_BE(256,0,0,0)")
	writeFixture(t, root, client, `export const CLIENT_VERSION = "../other";`)
	if _, err := readComponentVersion(root); err == nil {
		t.Fatal("overflowing version")
	}
	if _, err := readClientVersion(root); err == nil {
		t.Fatal("invalid archive name")
	}
	if _, err := readABI(root, "abi.h", "OTHER"); err == nil {
		t.Fatal("missing macro")
	}
}

func TestImgSourceArchive(t *testing.T) {
	root, err := findRepoRoot()
	if err != nil {
		t.Fatal(err)
	}
	// Exercise the public plugin interface without requiring a host compiler.
	p := packageBuilder{RepoRoot: root, meta: manifest{SDK: "img", Archive: "img.zip"}, Files: map[string]packageFile{}, vars: map[string]string{}}
	if err = p.imgSources(); err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	if err = p.archive(dir); err != nil {
		t.Fatal(err)
	}
	archive := filepath.Join(dir, p.meta.Archive)
	first, err := sha256FileHex(archive)
	if err != nil {
		t.Fatal(err)
	}
	secondDir := t.TempDir()
	if err = p.archive(secondDir); err != nil {
		t.Fatal(err)
	}
	if second, err := sha256FileHex(filepath.Join(secondDir, p.meta.Archive)); err != nil || second != first {
		t.Fatal("archive changed on rebuild", err)
	}
	entries := readZipEntries(t, archive)
	var m manifest
	if err = json.Unmarshal(entries["manifest.json"].data, &m); err != nil {
		t.Fatal(err)
	}
	if m.Archive != p.meta.Archive || m.SDK != "img" || m.ImgPluginABIVersion != 2 || m.ByteIOABIVersion != 1 ||
		m.ABI["byteio_abi_version"] != float64(m.ByteIOABIVersion) || len(m.Files)+2 != len(entries) {
		t.Fatal("incorrect metadata")
	}
	sums := string(entries["SHA256SUMS"].data)
	for name, e := range entries {
		if !e.mod.Equal(fixedModTime) || e.mode.Perm() != 0644 || len(e.data) == 0 || bytes.Contains(e.data, []byte("\r\n")) {
			t.Errorf("invalid timestamp or text: %s", name)
		}
		if name != "SHA256SUMS" && !strings.Contains(sums, fmt.Sprintf("%x  %s\n", sha256.Sum256(e.data), name)) {
			t.Errorf("checksum: %s", name)
		}
	}
	for _, file := range m.Files {
		data := entries[file.Path].data
		if int64(len(data)) != file.Size || fmt.Sprintf("%x", sha256.Sum256(data)) != file.SHA256 {
			t.Errorf("manifest: %s", file.Path)
		}
	}
	for name, source := range map[string]string{
		"include/img/byteio.h":       "byteio/include/byteio.h",
		"docs/SPEC.md":               "byteio/SPEC.md",
		"include/img/img_instance.h": "mkfs/include/img/img_instance.h",
	} {
		data, err := os.ReadFile(filepath.Join(root, source))
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(entries[name].data, bytes.ReplaceAll(data, []byte("\r\n"), []byte("\n"))) {
			t.Errorf("%s missing or differs from %s", name, source)
		}
	}
}

func TestRejectInvalidPayload(t *testing.T) {
	p := packageBuilder{Files: map[string]packageFile{}, RepoRoot: t.TempDir()}
	for _, name := range []string{"../escape", "C:/dir", "a\\b", ".", "/absolute", "a/target/x", "manifest.json", "SHA256SUMS", "a\nb"} {
		if p.add(name, nil, 0644) == nil {
			t.Errorf("accepted %q", name)
		}
	}
	if err := p.add("README.md", []byte("[broken](missing.md)"), 0644); err != nil {
		t.Fatal(err)
	}
	if p.add("README.md", nil, 0644) == nil {
		t.Error("duplicate entry")
	}
	if _, err := p.finalize(); err == nil {
		t.Error("broken link")
	}
	if err := p.add("missing.md", []byte(p.RepoRoot), 0644); err != nil {
		t.Fatal(err)
	}
	if _, err := p.finalize(); err == nil {
		t.Error("absolute source path")
	}
	if _, err := renderTemplate("{{NOT_SET}}", nil); err == nil {
		t.Error("missing template variable")
	}
}

func TestArtifactValidation(t *testing.T) {
	root := t.TempDir()
	file := filepath.Join(root, "host")
	writeFixture(t, root, "src/file.c", "source")
	read := func() error { _, _, err := readFreshArtifact(root, file, []string{"src"}, "rebuild"); return err }
	if read() == nil {
		t.Error("missing host")
	}
	writeFixture(t, root, "host", "invalid")
	if err := os.Chtimes(file, time.Unix(1, 0), time.Unix(1, 0)); err != nil {
		t.Fatal(err)
	}
	if err := read(); err == nil || !strings.Contains(err.Error(), "stale") {
		t.Fatal(err)
	}
	for _, target := range targets {
		if checkBinary(target, []byte("invalid"), false) == nil {
			t.Error(target)
		}
	}
}
