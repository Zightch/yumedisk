package config

import (
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
)

func ExecutableConfigPath() (string, error) {
	exePath, err := os.Executable()
	if err != nil {
		return "", fmt.Errorf("resolve executable path: %w", err)
	}
	return ConfigPathForExecutable(exePath), nil
}

// ResolveConfigPath returns the explicit path when one is given, otherwise the
// config file beside the executable.
func ResolveConfigPath(explicitPath string) (string, error) {
	if explicitPath != "" {
		return explicitPath, nil
	}
	return ExecutableConfigPath()
}

func ConfigPathForExecutable(exePath string) string {
	return filepath.Join(filepath.Dir(exePath), DefaultConfigFileName)
}

func LoadOrInitStorer(path string, stdout io.Writer) (StorerConfig, bool, error) {
	if _, err := os.Stat(path); err == nil {
		cfg, loadErr := LoadStorer(path)
		return cfg, false, loadErr
	} else if !errors.Is(err, fs.ErrNotExist) {
		return StorerConfig{}, false, fmt.Errorf("stat config: %w", err)
	}

	cfg, err := createStorerTemplate(path, stdout)
	if err != nil {
		return StorerConfig{}, false, err
	}
	return cfg, true, nil
}

func LoadOrInitGateway(path string, stdout io.Writer) (GatewayConfig, bool, error) {
	if _, err := os.Stat(path); err == nil {
		cfg, loadErr := LoadGateway(path)
		return cfg, false, loadErr
	} else if !errors.Is(err, fs.ErrNotExist) {
		return GatewayConfig{}, false, fmt.Errorf("stat config: %w", err)
	}

	cfg, err := createGatewayTemplate(path, stdout)
	if err != nil {
		return GatewayConfig{}, false, err
	}
	return cfg, true, nil
}

func LoadStorer(path string) (StorerConfig, error) {
	values, err := loadKeyValues(path)
	if err != nil {
		return StorerConfig{}, err
	}

	cfg := StorerConfig{
		Role:              StorerRole(getString(values, "role", "")),
		StorageFilePath:   getString(values, "storage_file_path", ""),
		StorageFileFormat: getString(values, "storage_file_format", DefaultStorageFileFormat),
		StorageMmap:       true,
		ClaimCodeRW:       getString(values, "claim_code_rw", ""),
		ClaimCodeRO:       getString(values, "claim_code_ro", ""), Whole: StorerWholeConfig{
			ListenAddr:      getString(values, "whole.listen_addr", DefaultWholeListenAddr),
			TLSCertFilePath: getString(values, "whole.tls_cert_file_path", ""),
			TLSKeyFilePath:  getString(values, "whole.tls_key_file_path", ""),
		},
		Storer: StorerRemoteConfig{
			GatewayAddr:     getString(values, "storer.gateway_addr", DefaultStorerGatewayAddr),
			GatewayToken:    getString(values, "storer.gateway_token", ""),
			TLSCertFilePath: getString(values, "storer.tls_cert_file_path", ""),
			TLSKeyFilePath:  getString(values, "storer.tls_key_file_path", ""),
		},
		Network: DefaultNetworkConfig(),
	}
	if value, ok, err := getBool(values, "storage_mmap"); err != nil {
		return StorerConfig{}, err
	} else if ok {
		cfg.StorageMmap = value
	}
	if value, ok, err := getUint64(values, "ram_size"); err != nil {
		return StorerConfig{}, err
	} else if ok {
		cfg.RamSizeMB = value
	}
	if value, ok, err := getBool(values, "network.compression_enabled"); err != nil {
		return StorerConfig{}, err
	} else if ok {
		cfg.Network = NewNetworkConfig(value)
	}
	if value, ok, err := getBool(values, "storer.tls_enabled"); err != nil {
		return StorerConfig{}, err
	} else if ok {
		cfg.Storer.TLSEnabled = value
	}
	if _, exists := values["whole.tls_ca_file_paths"]; exists {
		return StorerConfig{}, errors.New("whole.tls_ca_file_paths is not supported")
	}
	if value, ok, err := getStringArray(values, "storer.tls_ca_file_paths"); err != nil {
		return StorerConfig{}, err
	} else if ok {
		cfg.Storer.TLSCAFilePaths = value
	}
	cfg.configDir = filepath.Dir(path)
	if strings.TrimSpace(cfg.StorageFilePath) != "" {
		if normalized, auto, normalizeErr := NormalizeStorageFileFormat(cfg.StorageFileFormat); normalizeErr == nil && !auto {
			cfg.StorageFileFormat = normalized
		}
	}
	if err := cfg.Validate(); err != nil {
		return StorerConfig{}, err
	}
	return cfg, nil
}

func LoadGateway(path string) (GatewayConfig, error) {
	values, err := loadKeyValues(path)
	if err != nil {
		return GatewayConfig{}, err
	}

	cfg := GatewayConfig{
		Client: GatewayClientConfig{
			ListenAddr:      getString(values, "client.listen_addr", DefaultGatewayClientListenAddr),
			TLSCertFilePath: getString(values, "client.tls_cert_file_path", ""),
			TLSKeyFilePath:  getString(values, "client.tls_key_file_path", ""),
		},
		Storer: GatewayStorerConfig{
			ListenAddr:      getString(values, "storer.listen_addr", DefaultGatewayStorerListenAddr),
			GatewayToken:    getString(values, "storer.gateway_token", ""),
			TLSCertFilePath: getString(values, "storer.tls_cert_file_path", ""),
			TLSKeyFilePath:  getString(values, "storer.tls_key_file_path", ""),
		},
	}
	if _, exists := values["client.tls_ca_file_paths"]; exists {
		return GatewayConfig{}, errors.New("client.tls_ca_file_paths is not supported")
	}
	if value, ok, err := getStringArray(values, "storer.tls_ca_file_paths"); err != nil {
		return GatewayConfig{}, err
	} else if ok {
		cfg.Storer.TLSCAFilePaths = value
	}
	cfg.configDir = filepath.Dir(path)
	if err := cfg.Validate(); err != nil {
		return GatewayConfig{}, err
	}
	return cfg, nil
}
