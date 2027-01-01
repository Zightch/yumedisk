package main

import (
	"archive/tar"
	"archive/zip"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
)

var fixedModTime = time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)

type packageFile struct {
	Path string
	Data []byte
	Mode fs.FileMode
}

type packageBuilder struct {
	meta     manifest
	RepoRoot string
	Files    map[string]packageFile
	vars     map[string]string
}

func (b *packageBuilder) add(name string, data []byte, mode fs.FileMode) error {
	if err := validatePackagePath(name); err != nil {
		return err
	}
	if _, exists := b.Files[name]; exists || name == "manifest.json" || name == "SHA256SUMS" {
		return fmt.Errorf("duplicate or reserved package path %q", name)
	}
	b.Files[name] = packageFile{Path: name, Data: data, Mode: mode}
	return nil
}

var templateVarRE = regexp.MustCompile(`\{\{([A-Z0-9_]+)\}\}`)

func renderTemplate(text string, vars map[string]string) (string, error) {
	var missing []string
	out := templateVarRE.ReplaceAllStringFunc(text, func(match string) string {
		key := match[2 : len(match)-2]
		value, ok := vars[key]
		if !ok {
			missing = append(missing, key)
			return match
		}
		return value
	})
	if len(missing) > 0 {
		return "", fmt.Errorf("missing template variable(s): %s", strings.Join(missing, ", "))
	}
	return out, nil
}

func (b *packageBuilder) sortedFiles() []packageFile {
	names := make([]string, 0, len(b.Files))
	for name := range b.Files {
		names = append(names, name)
	}
	sort.Strings(names)
	files := make([]packageFile, 0, len(names))
	for _, name := range names {
		files = append(files, b.Files[name])
	}
	return files
}

func validatePackagePath(p string) error {
	if p == "." || !fs.ValidPath(p) || strings.ContainsAny(p, "\\:\r\n\x00") {
		return fmt.Errorf("invalid package path %q", p)
	}
	for _, segment := range strings.Split(p, "/") {
		if segment == ".git" || segment == "target" || strings.HasPrefix(segment, "build-") {
			return fmt.Errorf("forbidden path segment %q in package path %q", segment, p)
		}
	}
	return nil
}

var markdownLinkRE = regexp.MustCompile(`\[[^\]]*\]\(([^)]+)\)`)

func (b *packageBuilder) checkMarkdownLinks(fromPath string, data []byte) error {
	for _, match := range markdownLinkRE.FindAllStringSubmatch(string(data), -1) {
		target := strings.TrimSpace(match[1])
		if target == "" {
			continue
		}
		if idx := strings.IndexAny(target, " \t"); idx >= 0 {
			target = target[:idx]
		}
		if strings.HasPrefix(target, "<") && strings.HasSuffix(target, ">") {
			target = target[1 : len(target)-1]
		}
		if target == "" || strings.HasPrefix(target, "#") || strings.HasPrefix(target, "/") {
			continue
		}
		if strings.Contains(target, "://") || strings.HasPrefix(target, "mailto:") {
			continue
		}
		if idx := strings.Index(target, "#"); idx >= 0 {
			target = target[:idx]
		}
		if target == "" {
			continue
		}
		resolved := path.Clean(path.Join(path.Dir(fromPath), target))
		if _, ok := b.Files[resolved]; ok {
			continue
		}
		prefix := strings.TrimSuffix(resolved, "/") + "/"
		found := false
		for name := range b.Files {
			if strings.HasPrefix(name, prefix) {
				found = true
				break
			}
		}
		if !found {
			return fmt.Errorf("package doc %s has broken relative link %q (resolved to %q)",
				fromPath, match[1], resolved)
		}
	}
	return nil
}

func (b *packageBuilder) checkNoRepoRoot(fe packageFile) error {
	text := strings.ToLower(string(fe.Data))
	candidates := []string{
		b.RepoRoot,
		filepath.ToSlash(b.RepoRoot),
		strings.ReplaceAll(filepath.ToSlash(b.RepoRoot), "/", "\\"),
	}
	for _, candidate := range candidates {
		if candidate == "" {
			continue
		}
		if strings.Contains(text, strings.ToLower(candidate)) {
			return fmt.Errorf("package file %s contains repository absolute path %q", fe.Path, candidate)
		}
	}
	return nil
}

func (b *packageBuilder) validatePayload() ([]packageFile, error) {
	files := b.sortedFiles()
	for _, fe := range files {
		if err := validatePackagePath(fe.Path); err != nil {
			return nil, err
		}
		if err := b.checkNoRepoRoot(fe); err != nil {
			return nil, err
		}
		if strings.HasSuffix(strings.ToLower(fe.Path), ".md") {
			if err := b.checkMarkdownLinks(fe.Path, fe.Data); err != nil {
				return nil, err
			}
		}
	}
	return files, nil
}

type manifestFile struct {
	Path   string `json:"path"`
	Size   int64  `json:"size"`
	SHA256 string `json:"sha256"`
}

type manifest struct {
	SDK                 string         `json:"sdk"`
	DisplayName         string         `json:"display_name"`
	PackageVersion      string         `json:"package_version"`
	ComponentVersion    string         `json:"component_version,omitempty"`
	ABI                 map[string]any `json:"abi"`
	Platform            string         `json:"platform"`
	Arch                string         `json:"arch"`
	Archive             string         `json:"archive"`
	ImgPluginABIVersion int            `json:"img_plugin_abi_version,omitempty"`
	ByteIOABIVersion    int            `json:"byteio_abi_version,omitempty"`
	Build               map[string]any `json:"build,omitempty"`
	Files               []manifestFile `json:"files"`
}

func (b *packageBuilder) finalize() ([]packageFile, error) {
	payload, err := b.validatePayload()
	if err != nil {
		return nil, err
	}
	manifestFiles := make([]manifestFile, 0, len(payload))
	for _, fe := range payload {
		manifestFiles = append(manifestFiles, manifestFile{
			Path:   fe.Path,
			Size:   int64(len(fe.Data)),
			SHA256: sha256Hex(fe.Data),
		})
	}
	m := b.meta
	m.Files = manifestFiles
	manifestBytes, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return nil, err
	}
	manifestBytes = append(manifestBytes, '\n')
	all := append(payload, packageFile{"manifest.json", manifestBytes, 0644})
	var sums strings.Builder
	for _, fe := range manifestFiles {
		fmt.Fprintf(&sums, "%s  %s\n", fe.SHA256, fe.Path)
	}
	fmt.Fprintf(&sums, "%s  manifest.json\n", sha256Hex(manifestBytes))
	all = append(all, packageFile{"SHA256SUMS", []byte(sums.String()), 0644})
	return all, nil
}

func (b *packageBuilder) archive(dir string) error {
	files, err := b.finalize()
	if err != nil {
		return err
	}
	f, err := os.OpenFile(filepath.Join(dir, b.meta.Archive), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0644)
	if err != nil {
		return err
	}
	if strings.HasSuffix(b.meta.Archive, ".zip") {
		err = writeZip(f, files)
	} else {
		err = writeTarGz(f, files)
	}
	return errors.Join(err, f.Close())
}

func writeZip(w *os.File, files []packageFile) error {
	zw := zip.NewWriter(w)
	for _, fe := range files {
		header := &zip.FileHeader{
			Name:     fe.Path,
			Method:   zip.Deflate,
			Modified: fixedModTime,
		}
		header.SetMode(fe.Mode)
		writer, err := zw.CreateHeader(header)
		if err != nil {
			_ = zw.Close()
			return err
		}
		if _, err := writer.Write(fe.Data); err != nil {
			_ = zw.Close()
			return err
		}
	}
	return zw.Close()
}

func writeTarGz(w *os.File, files []packageFile) error {
	gw := gzip.NewWriter(w)
	gw.Header.ModTime = time.Time{}
	gw.Header.OS = 255
	tw := tar.NewWriter(gw)
	for _, fe := range files {
		header := &tar.Header{
			Name:     fe.Path,
			Mode:     int64(fe.Mode.Perm()),
			Size:     int64(len(fe.Data)),
			ModTime:  fixedModTime,
			Typeflag: tar.TypeReg,
			Format:   tar.FormatPAX,
		}
		if err := tw.WriteHeader(header); err != nil {
			_ = tw.Close()
			_ = gw.Close()
			return err
		}
		if _, err := tw.Write(fe.Data); err != nil {
			_ = tw.Close()
			_ = gw.Close()
			return err
		}
	}
	if err := tw.Close(); err != nil {
		_ = gw.Close()
		return err
	}
	return gw.Close()
}

func sha256Hex(data []byte) string {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}

func sha256FileHex(path string) (string, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return "", err
	}
	return sha256Hex(data), nil
}
