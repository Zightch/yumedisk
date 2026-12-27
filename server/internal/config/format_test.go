package config

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"yumedisk/server/internal/auth"
)

func TestNormalizeStorageFileFormat(t *testing.T) {
	t.Parallel()

	cases := []struct {
		input string
		norm  string
		auto  bool
	}{
		{"", "", true},
		{"AUTO", "", true},
		{"auto", "", true},
		{"Auto", "", true},
		{"aUtO", "", true},
		{"   ", "", true},
		{"VDI", "vdi", false},
		{"vdi-1_a", "vdi-1_a", false},
		{"QCOW2", "qcow2", false},
		{strings.Repeat("a", 64), strings.Repeat("a", 64), false},
	}
	for _, item := range cases {
		norm, auto, err := NormalizeStorageFileFormat(item.input)
		if err != nil {
			t.Fatalf("NormalizeStorageFileFormat(%q) error: %v", item.input, err)
		}
		if norm != item.norm || auto != item.auto {
			t.Fatalf("NormalizeStorageFileFormat(%q) = %q,%v want %q,%v", item.input, norm, auto, item.norm, item.auto)
		}
	}

	invalid := []string{
		"auto ",
		" auto",
		"../evil",
		"a/b",
		"a\\b",
		"a.b",
		"-abc",
		"_abc",
		"a b",
		"vdi:1",
		strings.Repeat("a", 65),
		"vdié",
	}
	for _, input := range invalid {
		if _, _, err := NormalizeStorageFileFormat(input); err == nil {
			t.Fatalf("NormalizeStorageFileFormat(%q) should fail", input)
		}
	}
}

func TestLoadStorerStorageFileFormatDefaultsAndParsing(t *testing.T) {
	t.Parallel()

	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	write := func(t *testing.T, extraLines ...string) StorerConfig {
		t.Helper()
		path := filepath.Join(t.TempDir(), "config.toml")
		lines := []string{
			`role = "whole"`,
			`storage_file_path = "disk.img"`,
			`claim_code_rw = "` + claimCode + `"`,
			`[whole]`,
			`listen_addr = "127.0.0.1:9736"`,
		}
		lines = append(lines[:2], append(extraLines, lines[2:]...)...)
		if err := os.WriteFile(path, []byte(strings.Join(lines, "\n")), 0o644); err != nil {
			t.Fatal(err)
		}
		cfg, err := LoadStorer(path)
		if err != nil {
			t.Fatalf("LoadStorer: %v", err)
		}
		return cfg
	}

	if cfg := write(t); cfg.StorageFileFormat != DefaultStorageFileFormat {
		t.Fatalf("omitted storage_file_format = %q, want AUTO", cfg.StorageFileFormat)
	} else if _, auto, err := cfg.StorageFileFormatSelection(); err != nil || !auto {
		t.Fatalf("omitted selection = auto:%v err:%v", auto, err)
	}

	for _, value := range []string{"", "AUTO", "auto", "AuTo"} {
		cfg := write(t, `storage_file_format = "`+value+`"`)
		_, auto, err := cfg.StorageFileFormatSelection()
		if err != nil || !auto {
			t.Fatalf("storage_file_format %q selection auto=%v err=%v", value, auto, err)
		}
	}

	cfg := write(t, `storage_file_format = "VDI"`)
	if cfg.StorageFileFormat != "vdi" {
		t.Fatalf("loaded VDI storage_file_format = %q, want normalized vdi", cfg.StorageFileFormat)
	}
	format, auto, err := cfg.StorageFileFormatSelection()
	if err != nil || auto || format != "vdi" {
		t.Fatalf("VDI selection = %q auto=%v err=%v", format, auto, err)
	}
}

func TestStorerConfigStorageFileFormatValidationIsFileOnly(t *testing.T) {
	t.Parallel()

	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	base := StorerConfig{
		Role:        StorerRoleWhole,
		ClaimCodeRW: claimCode,
		Whole:       StorerWholeConfig{ListenAddr: DefaultWholeListenAddr},
		Network:     DefaultNetworkConfig(),
	}

	fileCfg := base
	fileCfg.StorageFilePath = "disk.vdi"
	fileCfg.StorageFileFormat = "bad name"
	if err := fileCfg.Validate(); err == nil || !strings.Contains(err.Error(), "storage_file_format") {
		t.Fatalf("invalid file format should fail validation, got %v", err)
	}
	fileCfg.StorageFileFormat = "VDI"
	if err := fileCfg.Validate(); err != nil {
		t.Fatalf("valid uppercase file format should validate: %v", err)
	}

	ramCfg := base
	ramCfg.RamSizeMB = 8
	ramCfg.StorageFileFormat = "bad name"
	if err := ramCfg.Validate(); err != nil {
		t.Fatalf("ram_size mode should ignore storage_file_format: %v", err)
	}

	path := filepath.Join(t.TempDir(), "config.toml")
	content := strings.Join([]string{
		`role = "whole"`,
		`ram_size = 8`,
		`storage_file_format = "bad name"`,
		`claim_code_rw = "` + claimCode + `"`,
		`[whole]`,
		`listen_addr = "127.0.0.1:9736"`,
	}, "\n")
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := LoadStorer(path); err != nil {
		t.Fatalf("LoadStorer with ram_size should ignore invalid storage_file_format: %v", err)
	}
}

func TestSaveStorerPersistsStorageFileFormat(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "config.toml")
	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	cfg := StorerConfig{
		Role:              StorerRoleWhole,
		StorageFilePath:   "disk.vdi",
		StorageFileFormat: "vdi",
		ClaimCodeRW:       claimCode,
		Whole:             StorerWholeConfig{ListenAddr: DefaultWholeListenAddr},
		Network:           DefaultNetworkConfig(),
	}
	if err := SaveStorer(path, cfg); err != nil {
		t.Fatalf("save config: %v", err)
	}
	loaded, err := LoadStorer(path)
	if err != nil {
		t.Fatalf("load config: %v", err)
	}
	if loaded.StorageFileFormat != "vdi" {
		t.Fatalf("loaded storage_file_format = %q, want vdi", loaded.StorageFileFormat)
	}
	if !reflect.DeepEqual(loaded.StorageFileFormat, cfg.StorageFileFormat) {
		t.Fatalf("storage_file_format round trip mismatch")
	}
}
