package main

import (
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"time"
)

func latestSourceModTime(repoRoot string, rels []string) (time.Time, error) {
	var latest time.Time
	for _, rel := range rels {
		root := filepath.Join(repoRoot, filepath.FromSlash(rel))
		err := filepath.WalkDir(root, func(p string, d fs.DirEntry, walkErr error) error {
			if walkErr != nil {
				return walkErr
			}
			if d.IsDir() {
				return nil
			}
			info, err := d.Info()
			if err != nil {
				return err
			}
			if info.ModTime().After(latest) {
				latest = info.ModTime()
			}
			return nil
		})
		if err != nil {
			return time.Time{}, fmt.Errorf("scan source %s: %w", rel, err)
		}
	}
	return latest, nil
}

func readFreshArtifact(
	repoRoot, full string,
	sourceRels []string,
	hint string,
) ([]byte, string, error) {
	info, err := os.Stat(full)
	if err != nil {
		return nil, "", fmt.Errorf("required build artifact %s: %w (%s)", full, err, hint)
	}
	if !info.Mode().IsRegular() {
		return nil, "", fmt.Errorf("build artifact %s is not a regular file", full)
	}
	data, err := os.ReadFile(full)
	if err != nil {
		return nil, "", err
	}
	latest, err := latestSourceModTime(repoRoot, sourceRels)
	if err != nil {
		return nil, "", err
	}
	if latest.After(info.ModTime()) {
		return nil, "", fmt.Errorf(
			"stale build artifact %s (mtime %s) is older than source inputs (latest %s); rebuild before packaging (%s)",
			full,
			info.ModTime().Format(time.RFC3339),
			latest.Format(time.RFC3339),
			hint,
		)
	}
	return data, sha256Hex(data), nil
}
