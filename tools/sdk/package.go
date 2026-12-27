package main

import (
	"archive/tar"
	"archive/zip"
	"bytes"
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
	SDK                 string
	DisplayName         string
	ArchiveName         string
	ArchiveFormat       string // "zip" or "tar.gz"
	Platform            string
	Arch                string
	PackageVersion      string
	ComponentVersion    string
	ABI                 map[string]any
	ImgPluginABIVersion *int
	Build               map[string]any
	Vars                map[string]string
	Files               map[string]packageFile
	RepoRoot            string
	TemplateRoot        string
}

func newPackageBuilder(
	sdk, displayName, archiveName, archiveFormat, platform, arch, packageVersion, componentVersion string,
	abi map[string]any, imgABIVersion *int, repoRoot, templateRoot string,
) *packageBuilder {
	return &packageBuilder{
		SDK:                 sdk,
		DisplayName:         displayName,
		ArchiveName:         archiveName,
		ArchiveFormat:       archiveFormat,
		Platform:            platform,
		Arch:                arch,
		PackageVersion:      packageVersion,
		ComponentVersion:    componentVersion,
		ABI:                 abi,
		ImgPluginABIVersion: imgABIVersion,
		Vars:                map[string]string{"VERSION": packageVersion},
		Files:               map[string]packageFile{},
		RepoRoot:            repoRoot,
		TemplateRoot:        templateRoot,
	}
}

func (b *packageBuilder) add(filePath string, data []byte, mode fs.FileMode) {
	b.Files[filePath] = packageFile{
		Path: filePath,
		Data: append([]byte(nil), data...),
		Mode: mode,
	}
}

func (b *packageBuilder) addText(filePath, text string, mode fs.FileMode) {
	b.add(filePath, []byte(text), mode)
}

func (b *packageBuilder) addRepoFile(relPath, packagePath string, mode fs.FileMode) error {
	data, err := os.ReadFile(filepath.Join(b.RepoRoot, filepath.FromSlash(relPath)))
	if err != nil {
		return fmt.Errorf("read %s: %w", relPath, err)
	}
	b.add(packagePath, data, mode)
	return nil
}

func (b *packageBuilder) addTemplate(relPath, packagePath string, mode fs.FileMode) error {
	data, err := os.ReadFile(filepath.Join(b.TemplateRoot, filepath.FromSlash(relPath)))
	if err != nil {
		return fmt.Errorf("read template %s: %w", relPath, err)
	}
	rendered, err := renderTemplate(string(data), b.Vars)
	if err != nil {
		return fmt.Errorf("render template %s: %w", relPath, err)
	}
	b.addText(packagePath, rendered, mode)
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
	if p == "" || strings.Contains(p, "\\") || strings.HasPrefix(p, "/") {
		return fmt.Errorf("invalid package path %q", p)
	}
	if path.Clean(p) != p || p == "." || p == ".." || strings.HasPrefix(p, "../") {
		return fmt.Errorf("invalid package path %q", p)
	}
	for _, segment := range strings.Split(p, "/") {
		if segment == "" || segment == "." || segment == ".." {
			return fmt.Errorf("invalid package path %q", p)
		}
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
	ImgPluginABIVersion *int           `json:"img_plugin_abi_version,omitempty"`
	Build               map[string]any `json:"build,omitempty"`
	Files               []manifestFile `json:"files"`
}

type packageResult struct {
	ArchiveName   string
	Path          string
	Size          int64
	SHA256        string
	FileCount     int
	ManifestFiles []manifestFile
}

func (b *packageBuilder) finalize() ([]packageFile, []manifestFile, error) {
	payload, err := b.validatePayload()
	if err != nil {
		return nil, nil, err
	}
	manifestFiles := make([]manifestFile, 0, len(payload))
	for _, fe := range payload {
		manifestFiles = append(manifestFiles, manifestFile{
			Path:   fe.Path,
			Size:   int64(len(fe.Data)),
			SHA256: sha256Hex(fe.Data),
		})
	}
	m := manifest{
		SDK:                 b.SDK,
		DisplayName:         b.DisplayName,
		PackageVersion:      b.PackageVersion,
		ComponentVersion:    b.ComponentVersion,
		ABI:                 b.ABI,
		Platform:            b.Platform,
		Arch:                b.Arch,
		Archive:             b.ArchiveName,
		ImgPluginABIVersion: b.ImgPluginABIVersion,
		Build:               b.Build,
		Files:               manifestFiles,
	}
	manifestBytes, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return nil, nil, err
	}
	manifestBytes = append(manifestBytes, '\n')
	b.add("manifest.json", manifestBytes, 0o644)

	all := b.sortedFiles()
	var sums strings.Builder
	for _, fe := range all {
		fmt.Fprintf(&sums, "%s  %s\n", sha256Hex(fe.Data), fe.Path)
	}
	b.addText("SHA256SUMS", sums.String(), 0o644)
	all = b.sortedFiles()
	return all, manifestFiles, nil
}

func buildAndWritePackage(b *packageBuilder, outDir string) (packageResult, error) {
	allFiles, manifestFiles, err := b.finalize()
	if err != nil {
		return packageResult{}, err
	}
	archivePath := filepath.Join(outDir, b.ArchiveName)
	if err := writeArchive(b.ArchiveFormat, archivePath, allFiles); err != nil {
		return packageResult{}, err
	}
	data, err := os.ReadFile(archivePath)
	if err != nil {
		return packageResult{}, err
	}
	return packageResult{
		ArchiveName:   b.ArchiveName,
		Path:          archivePath,
		Size:          int64(len(data)),
		SHA256:        sha256Hex(data),
		FileCount:     len(allFiles),
		ManifestFiles: manifestFiles,
	}, nil
}

func writeArchive(format, targetPath string, files []packageFile) error {
	dir := filepath.Dir(targetPath)
	tmp, err := os.CreateTemp(dir, ".sdk-*.tmp")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := func() {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
	}

	switch format {
	case "zip":
		err = writeZip(tmp, files)
	case "tar.gz":
		err = writeTarGz(tmp, files)
	default:
		err = fmt.Errorf("unsupported archive format %q", format)
	}
	if err != nil {
		cleanup()
		return err
	}
	if err := tmp.Sync(); err != nil {
		cleanup()
		return err
	}
	if err := tmp.Close(); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	_ = os.Remove(targetPath)
	if err := os.Rename(tmpName, targetPath); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	return nil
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

var (
	peMagic  = []byte{'M', 'Z'}
	arMagic  = []byte("!<arch>\n")
	elfMagic = []byte{0x7f, 'E', 'L', 'F'}
)

func checkPE64(data []byte) error {
	if len(data) < 0x40 || !bytes.HasPrefix(data, peMagic) {
		return errors.New("not a PE file")
	}
	offset := int(uint32(data[0x3c]) | uint32(data[0x3d])<<8 | uint32(data[0x3e])<<16 | uint32(data[0x3f])<<24)
	if offset <= 0 || offset+6 > len(data) || !bytes.Equal(data[offset:offset+4], []byte{'P', 'E', 0, 0}) {
		return errors.New("invalid PE signature")
	}
	machine := uint16(data[offset+4]) | uint16(data[offset+5])<<8
	if machine != 0x8664 {
		return fmt.Errorf("PE machine 0x%04x is not x64", machine)
	}
	return nil
}

func checkELF64(data []byte, machine uint16, archName string) error {
	if len(data) < 64 || !bytes.HasPrefix(data, elfMagic) {
		return errors.New("not an ELF file")
	}
	if data[4] != 2 {
		return errors.New("ELF file is not 64-bit")
	}
	if data[5] != 1 {
		return errors.New("ELF file is not little-endian")
	}
	actual := uint16(data[18]) | uint16(data[19])<<8
	if actual != machine {
		return fmt.Errorf("ELF machine %d is not %s", actual, archName)
	}
	return nil
}

func checkELF64AMD64(data []byte) error {
	return checkELF64(data, 62, "x86-64")
}

func checkELF64ARM64(data []byte) error {
	return checkELF64(data, 183, "AArch64")
}

func checkArchiveLib(data []byte) error {
	if !bytes.HasPrefix(data, arMagic) && !bytes.HasPrefix(data, peMagic) {
		return errors.New("import library is neither an ar archive nor a PE import library")
	}
	return nil
}

func sha256FileHex(path string) (string, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return "", err
	}
	return sha256Hex(data), nil
}
