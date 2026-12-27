package config

import (
	"fmt"
	"strconv"
	"strings"
)

func SaveStorer(path string, cfg StorerConfig) error {
	if err := cfg.Validate(); err != nil {
		return err
	}

	storageLine := fmt.Sprintf("storage_file_path = %q", cfg.StorageFilePath)
	storedFormat := cfg.StorageFileFormat
	if cfg.RamSizeMB > 0 {
		storageLine = fmt.Sprintf("ram_size = %d", cfg.RamSizeMB)
	} else if normalized, auto, err := NormalizeStorageFileFormat(cfg.StorageFileFormat); err == nil && !auto {
		storedFormat = normalized
	}
	content := fmt.Sprintf(
		"role = %q\n%s\nstorage_file_format = %q\nstorage_mmap = %t\nclaim_code_rw = %q\nclaim_code_ro = %q\n\n[whole]\nlisten_addr = %q\ntls_cert_file_path = %q\ntls_key_file_path = %q\n\n[storer]\ngateway_addr = %q\ngateway_token = %q\ntls_enabled = %t\ntls_cert_file_path = %q\ntls_key_file_path = %q\ntls_ca_file_paths = %s\n\n[network]\ncompression_enabled = %t\n",
		string(cfg.Role),
		storageLine,
		storedFormat,
		cfg.StorageMmap,
		cfg.ClaimCodeRW,
		cfg.ClaimCodeRO,
		cfg.Whole.ListenAddr,
		cfg.Whole.TLSCertFilePath,
		cfg.Whole.TLSKeyFilePath,
		cfg.Storer.GatewayAddr,
		cfg.Storer.GatewayToken,
		cfg.Storer.TLSEnabled,
		cfg.Storer.TLSCertFilePath,
		cfg.Storer.TLSKeyFilePath,
		formatStringArray(cfg.Storer.TLSCAFilePaths),
		cfg.Network.CompressionEnabled(),
	)
	return writeConfig(path, content)
}

func SaveGateway(path string, cfg GatewayConfig) error {
	if err := cfg.Validate(); err != nil {
		return err
	}

	content := fmt.Sprintf(
		"[client]\nlisten_addr = %q\ntls_cert_file_path = %q\ntls_key_file_path = %q\n\n[storer]\nlisten_addr = %q\ngateway_token = %q\ntls_cert_file_path = %q\ntls_key_file_path = %q\ntls_ca_file_paths = %s\n",
		cfg.Client.ListenAddr,
		cfg.Client.TLSCertFilePath,
		cfg.Client.TLSKeyFilePath,
		cfg.Storer.ListenAddr,
		cfg.Storer.GatewayToken,
		cfg.Storer.TLSCertFilePath,
		cfg.Storer.TLSKeyFilePath,
		formatStringArray(cfg.Storer.TLSCAFilePaths),
	)
	return writeConfig(path, content)
}

func formatStringArray(values []string) string {
	if len(values) == 0 {
		return "[]"
	}
	quoted := make([]string, len(values))
	for index, value := range values {
		quoted[index] = strconv.Quote(value)
	}
	return "[" + strings.Join(quoted, ", ") + "]"
}
