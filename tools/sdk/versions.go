package main

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
)

func findRepoRoot() (string, error) {
	dir, err := os.Getwd()
	if err != nil {
		return "", err
	}
	for {
		if isFile(filepath.Join(dir, "tools", "sdk", "go.mod")) {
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

func readABI(root, header, macro string) (int, error) {
	contents, err := os.ReadFile(filepath.Join(root, header))
	if err != nil {
		return 0, err
	}
	pattern := regexp.MustCompile(`(?m)^\s*#\s*define\s+` + regexp.QuoteMeta(macro) + `\s+([0-9]+)[uU]?\b`)
	match := pattern.FindSubmatch(contents)
	if match == nil {
		return 0, fmt.Errorf("%s missing from %s", macro, header)
	}
	version, err := strconv.Atoi(string(match[1]))
	if err != nil || version < 1 {
		return 0, fmt.Errorf("invalid %s: %q", macro, match[1])
	}
	return version, nil
}
