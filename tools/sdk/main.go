package main

import (
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
)

type target struct{ name, sdk, platform, arch string }

var targets = []target{
	{"ak", "appkernel", "windows", "x64"},
	{"img-windows", "img", "windows", "x64"},
	{"img-linux-amd64", "img", "linux", "amd64"},
	{"img-linux-arm64", "img", "linux", "arm64"},
	{"byteio", "byteio", "any", "any"},
}

func targetNames() string {
	var names []string
	for _, t := range targets {
		names = append(names, t.name)
	}
	return strings.Join(names, ",")
}

func parseTargets(raw string) ([]target, error) {
	var result []target
	for _, token := range strings.Split(raw, ",") {
		name := strings.TrimSpace(token)
		if name == "" {
			continue
		}
		if name == "img-linux" {
			name = "img-linux-amd64"
		}
		i := slices.IndexFunc(targets, func(t target) bool { return t.name == name })
		if i < 0 {
			return nil, fmt.Errorf("unknown target %q (valid: %s)", name, targetNames())
		}
		if !slices.Contains(result, targets[i]) {
			result = append(result, targets[i])
		}
	}
	if len(result) == 0 {
		return nil, errors.New("no targets selected")
	}
	return result, nil
}

type build struct {
	root, out, work        string
	linuxAMD64, linuxARM64 string
}

func main() {
	var b build
	flag.StringVar(&b.root, "repo", "", "repository root (default: auto)")
	flag.StringVar(&b.out, "out", "", "archive directory (default: <repo>/dist/sdk)")
	flag.StringVar(&b.linuxAMD64, "linux-amd64-host-dir", os.Getenv("YUMEDISK_LINUX_AMD64_HOST_DIR"), "use an existing Linux amd64 host and raw plugin")
	flag.StringVar(&b.linuxARM64, "linux-arm64-host-dir", os.Getenv("YUMEDISK_LINUX_ARM64_HOST_DIR"), "use an existing Linux arm64 host and raw plugin")
	legacy := flag.String("linux-host-dir", os.Getenv("YUMEDISK_LINUX_HOST_DIR"), "alias for -linux-amd64-host-dir")
	selection := flag.String("targets", targetNames(), "comma-separated SDK targets")
	flag.Parse()
	if flag.NArg() != 0 {
		flag.Usage()
		os.Exit(2)
	}
	if b.linuxAMD64 == "" {
		b.linuxAMD64 = *legacy
	}
	if err := b.run(*selection); err != nil {
		fmt.Fprintln(os.Stderr, "sdk:", err)
		os.Exit(1)
	}
}

func (b build) hostDir(t target) string {
	if t.platform != "linux" {
		return ""
	}
	if t.arch == "arm64" {
		return b.linuxARM64
	}
	return b.linuxAMD64
}

func (b build) run(selection string) error {
	selected, err := parseTargets(selection)
	if err != nil {
		return err
	}
	if b.root == "" {
		b.root, err = findRepoRoot()
		if err != nil {
			return err
		}
	}
	b.root, err = filepath.Abs(b.root)
	if err != nil {
		return err
	}
	if b.out == "" {
		b.out = filepath.Join(b.root, "dist", "sdk")
	}
	b.out, err = filepath.Abs(b.out)
	if err != nil {
		return err
	}
	for _, t := range selected {
		if t.platform == "windows" && runtime.GOOS != "windows" {
			return fmt.Errorf("%s requires a Windows build host", t.name)
		}
		if t.platform == "linux" && runtime.GOOS != "linux" && b.hostDir(t) == "" {
			return fmt.Errorf("%s requires -linux-%s-host-dir on %s", t.name, t.arch, runtime.GOOS)
		}
	}
	if err = os.MkdirAll(b.out, 0755); err != nil {
		return err
	}
	b.work, err = os.MkdirTemp(b.out, ".sdk-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(b.work)
	// A failed compile, missing dependency or invalid archive leaves all prior releases intact.
	var archives []string
	for _, t := range selected {
		pkg, err := b.prepare(t)
		if err != nil {
			return fmt.Errorf("%s: %w", t.name, err)
		}
		if err = pkg.archive(b.work); err != nil {
			return fmt.Errorf("%s: %w", t.name, err)
		}
		archives = append(archives, pkg.meta.Archive)
	}
	return b.publish(archives)
}

// Check every destination before publishing. Replace each file in place so a
// locked destination never loses its previous contents. This is not a multi-file transaction.
func (b build) publish(names []string) error {
	digests := make([]string, len(names))
	for i, name := range names {
		dest := filepath.Join(b.out, name)
		info, err := os.Lstat(dest)
		if err == nil && !info.Mode().IsRegular() {
			return fmt.Errorf("refusing to replace non-file %s", dest)
		}
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
		digests[i], err = sha256FileHex(filepath.Join(b.work, name))
		if err != nil {
			return err
		}
	}
	for i, name := range names {
		dest := filepath.Join(b.out, name)
		if err := os.Rename(filepath.Join(b.work, name), dest); err != nil {
			return err
		}
		fmt.Printf("%s  %s\n", digests[i], dest)
	}
	return nil
}
