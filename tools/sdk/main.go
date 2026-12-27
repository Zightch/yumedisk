package main

import (
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
)

const allTargets = "ak,img-windows,img-linux-amd64,img-linux-arm64"

func main() {
	linuxAMD64Default := os.Getenv("YUMEDISK_LINUX_AMD64_HOST_DIR")
	if linuxAMD64Default == "" {
		linuxAMD64Default = os.Getenv("YUMEDISK_LINUX_HOST_DIR")
	}
	linuxARM64Default := os.Getenv("YUMEDISK_LINUX_ARM64_HOST_DIR")
	outFlag := flag.String("out", "", "output directory (default: <repo>/dist/sdk)")
	repoFlag := flag.String("repo", "", "repository root (default: detect from working directory)")
	linuxAMD64HostFlag := flag.String("linux-amd64-host-dir", linuxAMD64Default, "directory containing Linux amd64 yumedisk-mkfs and yumedisk-img.raw.so")
	linuxARM64HostFlag := flag.String("linux-arm64-host-dir", linuxARM64Default, "directory containing Linux arm64 yumedisk-mkfs and yumedisk-img.raw.so")
	linuxHostFlag := flag.String("linux-host-dir", "", "deprecated alias for -linux-amd64-host-dir")
	targetsFlag := flag.String("targets", allTargets, "comma-separated targets: ak, img-windows, img-linux-amd64, img-linux-arm64")
	flag.Parse()

	linuxAMD64HostDir := *linuxAMD64HostFlag
	if linuxAMD64HostDir == "" {
		linuxAMD64HostDir = *linuxHostFlag
	}
	if err := run(*repoFlag, *outFlag, linuxAMD64HostDir, *linuxARM64HostFlag, *targetsFlag); err != nil {
		fmt.Fprintf(os.Stderr, "sdk: %v\n", err)
		os.Exit(1)
	}
}

func run(repoFlag, outFlag, linuxAMD64HostDir, linuxARM64HostDir, targetsFlag string) error {
	repoRoot := repoFlag
	if repoRoot == "" {
		root, err := findRepoRoot()
		if err != nil {
			return err
		}
		repoRoot = root
	}
	absRepo, err := filepath.Abs(repoRoot)
	if err != nil {
		return err
	}
	absRepo = filepath.Clean(absRepo)
	if !isFile(filepath.Join(absRepo, "windows", "shared", "yumedisk_proto.h")) {
		return fmt.Errorf("%s is not a repository root (missing windows/shared/yumedisk_proto.h)", absRepo)
	}

	componentVersion, err := readComponentVersion(absRepo)
	if err != nil {
		return err
	}
	clientVersion, err := readClientVersion(absRepo)
	if err != nil {
		return err
	}
	imgABIVersion, err := readImgPluginABIVersion(absRepo)
	if err != nil {
		return err
	}

	outDir := outFlag
	if outDir == "" {
		outDir = filepath.Join(absRepo, "dist", "sdk")
	}
	absOut, err := filepath.Abs(outDir)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(absOut, 0o755); err != nil {
		return err
	}

	targets, err := parseTargets(targetsFlag)
	if err != nil {
		return err
	}
	templateRoot := filepath.Join(absRepo, "tools", "sdk", "templates")
	fmt.Printf("repository: %s\ncomponent version: %s\nclient version: %s\nimg plugin ABI: %d\noutput: %s\n",
		absRepo, componentVersion, clientVersion, imgABIVersion, absOut)

	for _, target := range targets {
		var builder *packageBuilder
		switch target {
		case "ak":
			builder, err = buildAppKernelPackage(absRepo, templateRoot, componentVersion)
		case "img-windows":
			builder, err = buildImgPackage(absRepo, templateRoot, clientVersion, imgABIVersion, "windows", "x64", "")
		case "img-linux-amd64":
			if strings.TrimSpace(linuxAMD64HostDir) == "" {
				return errors.New("target img-linux-amd64 requires -linux-amd64-host-dir (or YUMEDISK_LINUX_AMD64_HOST_DIR)")
			}
			builder, err = buildImgPackage(absRepo, templateRoot, clientVersion, imgABIVersion, "linux", "amd64", linuxAMD64HostDir)
		case "img-linux-arm64":
			if strings.TrimSpace(linuxARM64HostDir) == "" {
				return errors.New("target img-linux-arm64 requires -linux-arm64-host-dir (or YUMEDISK_LINUX_ARM64_HOST_DIR)")
			}
			builder, err = buildImgPackage(absRepo, templateRoot, clientVersion, imgABIVersion, "linux", "arm64", linuxARM64HostDir)
		default:
			return fmt.Errorf("unknown target %q", target)
		}
		if err != nil {
			return fmt.Errorf("%s: %w", target, err)
		}
		result, err := buildAndWritePackage(builder, absOut)
		if err != nil {
			return fmt.Errorf("%s: %w", target, err)
		}
		fmt.Printf("\n%s\n  file:    %s\n  size:    %d bytes\n  sha256:  %s\n  files:   %d\n",
			result.ArchiveName, result.Path, result.Size, result.SHA256, result.FileCount)
		for _, fe := range result.ManifestFiles {
			fmt.Printf("    %s  %d  %s\n", fe.SHA256, fe.Size, fe.Path)
		}
	}
	return nil
}

func parseTargets(raw string) ([]string, error) {
	seen := map[string]bool{}
	var targets []string
	for _, part := range strings.Split(raw, ",") {
		name := strings.TrimSpace(part)
		if name == "" {
			continue
		}
		if name == "img-linux" {
			name = "img-linux-amd64"
		}
		switch name {
		case "ak", "img-windows", "img-linux-amd64", "img-linux-arm64":
		default:
			return nil, fmt.Errorf("unknown target %q (valid: %s)", name, allTargets)
		}
		if !seen[name] {
			seen[name] = true
			targets = append(targets, name)
		}
	}
	if len(targets) == 0 {
		return nil, errors.New("no targets selected")
	}
	return targets, nil
}

func findRepoRoot() (string, error) {
	dir, err := os.Getwd()
	if err != nil {
		return "", err
	}
	for {
		if isFile(filepath.Join(dir, "windows", "shared", "yumedisk_proto.h")) &&
			isFile(filepath.Join(dir, "mkfs", "include", "img", "img_plugin.h")) {
			return dir, nil
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			break
		}
		dir = parent
	}
	return "", errors.New("repository root not found; run from the repository or pass -repo")
}

func isFile(path string) bool {
	info, err := os.Stat(path)
	return err == nil && info.Mode().IsRegular()
}

var componentVersionRE = regexp.MustCompile(
	`(?m)^\s*#\s*define\s+YUMEDISK_COMPONENT_VERSION_BE\s+YUMEDISK_VERSION_BE\(\s*([0-9]+)[uU]?\s*,\s*([0-9]+)[uU]?\s*,\s*([0-9]+)[uU]?\s*,\s*([0-9]+)[uU]?\s*\)`)

func readComponentVersion(repoRoot string) (string, error) {
	data, err := os.ReadFile(filepath.Join(repoRoot, "windows", "shared", "yumedisk_proto.h"))
	if err != nil {
		return "", err
	}
	match := componentVersionRE.FindSubmatch(data)
	if match == nil {
		return "", errors.New("YUMEDISK_COMPONENT_VERSION_BE not found in windows/shared/yumedisk_proto.h")
	}
	parts := make([]string, 4)
	for i := 0; i < 4; i++ {
		value, err := strconv.Atoi(string(match[i+1]))
		if err != nil || value < 0 || value > 255 {
			return "", fmt.Errorf("invalid component version component %q", string(match[i+1]))
		}
		parts[i] = strconv.Itoa(value)
	}
	return strings.Join(parts, "."), nil
}

var clientVersionRE = regexp.MustCompile(
	`(?m)^\s*export\s+const\s+CLIENT_VERSION\s*=\s*["']([^"']+)["']\s*;`)

func readClientVersion(repoRoot string) (string, error) {
	const relPath = "windows/tauri-client/src/entities/appInfo/model.ts"
	data, err := os.ReadFile(filepath.Join(repoRoot, filepath.FromSlash(relPath)))
	if err != nil {
		return "", err
	}
	match := clientVersionRE.FindSubmatch(data)
	if match == nil {
		return "", fmt.Errorf("CLIENT_VERSION not found in %s", relPath)
	}
	version := string(match[1])
	if version == "" || strings.TrimSpace(version) != version {
		return "", fmt.Errorf("invalid CLIENT_VERSION %q in %s", version, relPath)
	}
	if strings.ContainsAny(version, `\/:*?"<>|`) {
		return "", fmt.Errorf("CLIENT_VERSION %q contains invalid filename characters", version)
	}
	return version, nil
}

var imgABIVersionRE = regexp.MustCompile(
	`(?m)^\s*#\s*define\s+IMG_PLUGIN_ABI_VERSION\s+([0-9]+)[uU]?\b`)

func readImgPluginABIVersion(repoRoot string) (int, error) {
	data, err := os.ReadFile(filepath.Join(repoRoot, "mkfs", "include", "img", "img_plugin.h"))
	if err != nil {
		return 0, err
	}
	match := imgABIVersionRE.FindSubmatch(data)
	if match == nil {
		return 0, errors.New("IMG_PLUGIN_ABI_VERSION not found in mkfs/include/img/img_plugin.h")
	}
	value, err := strconv.Atoi(string(match[1]))
	if err != nil || value <= 0 {
		return 0, fmt.Errorf("invalid IMG_PLUGIN_ABI_VERSION %q", string(match[1]))
	}
	return value, nil
}
