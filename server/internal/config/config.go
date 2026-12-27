package config

import (
	"errors"
	"fmt"
	"path/filepath"
	"strings"
	"yumedisk/server/internal/auth"
)

const (
	DefaultWholeListenAddr         = "127.0.0.1:9736"
	DefaultGatewayClientListenAddr = "127.0.0.1:9736"
	DefaultGatewayStorerListenAddr = "127.0.0.1:9836"
	DefaultStorerGatewayAddr       = "127.0.0.1:9836"
	DefaultClaimSecretLen          = 64
	DefaultGatewayTokenLen         = 64
	DefaultConfigFileName          = "config.toml"
	DefaultStorageFileFormat       = "AUTO"
	StorageFileFormatMaxLen        = 64
)

const randomSecretAlphabet = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"

type StorerRole string

const (
	StorerRoleWhole  StorerRole = "whole"
	StorerRoleStorer StorerRole = "storer"
)

type StorerWholeConfig struct {
	ListenAddr      string
	TLSCertFilePath string
	TLSKeyFilePath  string
}

type StorerRemoteConfig struct {
	GatewayAddr     string
	GatewayToken    string
	TLSEnabled      bool
	TLSCertFilePath string
	TLSKeyFilePath  string
	TLSCAFilePaths  []string
}

type NetworkConfig struct {
	compressionEnabled bool
}

type StorerConfig struct {
	Role              StorerRole
	StorageFilePath   string
	StorageFileFormat string
	StorageMmap       bool
	RamSizeMB         uint64
	ClaimCodeRW       string
	ClaimCodeRO       string
	Whole             StorerWholeConfig
	Storer            StorerRemoteConfig
	Network           NetworkConfig
	configDir         string
}

type GatewayClientConfig struct {
	ListenAddr      string
	TLSCertFilePath string
	TLSKeyFilePath  string
}

type GatewayStorerConfig struct {
	ListenAddr      string
	GatewayToken    string
	TLSCertFilePath string
	TLSKeyFilePath  string
	TLSCAFilePaths  []string
}

type GatewayConfig struct {
	Client    GatewayClientConfig
	Storer    GatewayStorerConfig
	configDir string
}

func (c StorerConfig) Validate() error {
	switch c.Role {
	case StorerRoleWhole, StorerRoleStorer:
	default:
		return fmt.Errorf("invalid role: %q", c.Role)
	}

	hasStorageFile := strings.TrimSpace(c.StorageFilePath) != ""
	hasRAM := c.RamSizeMB > 0
	if hasStorageFile == hasRAM {
		return errors.New("exactly one of storage_file_path or ram_size must be configured")
	}
	if hasStorageFile {
		if _, _, err := NormalizeStorageFileFormat(c.StorageFileFormat); err != nil {
			return err
		}
	}
	materialRW, err := auth.ParseClaimCode(c.ClaimCodeRW)
	if err != nil {
		return fmt.Errorf("invalid claim_code_rw: %w", err)
	}
	if strings.TrimSpace(c.ClaimCodeRO) != "" {
		materialRO, err := auth.ParseClaimCode(c.ClaimCodeRO)
		if err != nil {
			return fmt.Errorf("invalid claim_code_ro: %w", err)
		}
		if materialRO.DiskID == materialRW.DiskID {
			return errors.New("claim_code_ro must derive a different disk_id")
		}
	}

	switch c.Role {
	case StorerRoleWhole:
		if strings.TrimSpace(c.Whole.ListenAddr) == "" {
			return errors.New("whole.listen_addr must not be empty")
		}
		if err := requireTLSKeyPair("whole", c.Whole.TLSCertFilePath, c.Whole.TLSKeyFilePath, false); err != nil {
			return err
		}
	case StorerRoleStorer:
		if strings.TrimSpace(c.Storer.GatewayAddr) == "" {
			return errors.New("storer.gateway_addr must not be empty")
		}
		if strings.TrimSpace(c.Storer.GatewayToken) == "" {
			return errors.New("storer.gateway_token must not be empty")
		}
		if err := requireTLSKeyPair("storer", c.Storer.TLSCertFilePath, c.Storer.TLSKeyFilePath, false); err != nil {
			return err
		}
		if err := validatePaths("storer.tls_ca_file_paths", c.Storer.TLSCAFilePaths); err != nil {
			return err
		}
	}
	return nil
}

func (c StorerConfig) ClaimMaterialRW() (auth.Material, error) {
	return auth.ParseClaimCode(c.ClaimCodeRW)
}

func (c StorerConfig) RamSizeBytes() (uint64, error) {
	if c.RamSizeMB == 0 {
		return 0, errors.New("ram_size is not configured")
	}
	const maxUint64 = ^uint64(0)
	const bytesPerMB = uint64(1024 * 1024)
	if c.RamSizeMB > maxUint64/bytesPerMB {
		return 0, errors.New("ram_size is too large")
	}
	return c.RamSizeMB * bytesPerMB, nil
}

// NormalizeStorageFileFormat applies the mkfs format-name rules. An omitted or
// empty value, or AUTO in any ASCII case, selects automatic selection and
// returns an empty format with auto=true. Explicit names are ASCII-lowercased
// and validated as [a-z0-9][a-z0-9_-]* with at most 64 bytes.
func NormalizeStorageFileFormat(input string) (format string, auto bool, err error) {
	if strings.TrimSpace(input) == "" || strings.EqualFold(input, DefaultStorageFileFormat) {
		return "", true, nil
	}
	length := len(input)
	if length == 0 || length > StorageFileFormatMaxLen {
		return "", false, fmt.Errorf("invalid storage_file_format %q", input)
	}
	normalized := make([]byte, length)
	for index := 0; index < length; index++ {
		ch := input[index]
		if ch >= 'A' && ch <= 'Z' {
			ch = ch - 'A' + 'a'
		}
		normalized[index] = ch
	}
	if !isValidStorageFileFormatName(normalized) {
		return "", false, fmt.Errorf("invalid storage_file_format %q", input)
	}
	return string(normalized), false, nil
}

func isValidStorageFileFormatName(name []byte) bool {
	if len(name) == 0 || len(name) > StorageFileFormatMaxLen {
		return false
	}
	first := name[0]
	if !((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9')) {
		return false
	}
	for _, ch := range name[1:] {
		if !((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') {
			return false
		}
	}
	return true
}

func (c StorerConfig) StorageFileFormatSelection() (string, bool, error) {
	return NormalizeStorageFileFormat(c.StorageFileFormat)
}

func (c StorerConfig) StorageDescription() string {
	if c.RamSizeMB > 0 {
		return fmt.Sprintf("ram:%dMB", c.RamSizeMB)
	}
	return c.StorageFilePath
}

func (c StorerConfig) ClaimMaterialRO() (auth.Material, bool, error) {
	if strings.TrimSpace(c.ClaimCodeRO) == "" {
		return auth.Material{}, false, nil
	}
	material, err := auth.ParseClaimCode(c.ClaimCodeRO)
	if err != nil {
		return auth.Material{}, false, err
	}
	return material, true, nil
}

func (c StorerConfig) DiskIDRW() (string, error) {
	material, err := c.ClaimMaterialRW()
	if err != nil {
		return "", err
	}
	return material.DiskID, nil
}

func (c StorerConfig) DiskIDRO() (string, bool, error) {
	material, ok, err := c.ClaimMaterialRO()
	if err != nil || !ok {
		return "", ok, err
	}
	return material.DiskID, true, nil
}

func (c StorerConfig) ResolveTLSPath(path string) string {
	return resolvePath(c.configDir, path)
}

func (c GatewayConfig) ResolveTLSPath(path string) string {
	return resolvePath(c.configDir, path)
}

func (c GatewayConfig) Validate() error {
	if strings.TrimSpace(c.Client.ListenAddr) == "" {
		return errors.New("client.listen_addr must not be empty")
	}
	if err := requireTLSKeyPair("client", c.Client.TLSCertFilePath, c.Client.TLSKeyFilePath, false); err != nil {
		return err
	}
	if strings.TrimSpace(c.Storer.ListenAddr) == "" {
		return errors.New("storer.listen_addr must not be empty")
	}
	if strings.TrimSpace(c.Storer.GatewayToken) == "" {
		return errors.New("storer.gateway_token must not be empty")
	}
	if err := requireTLSKeyPair("storer", c.Storer.TLSCertFilePath, c.Storer.TLSKeyFilePath, false); err != nil {
		return err
	}
	if err := validatePaths("storer.tls_ca_file_paths", c.Storer.TLSCAFilePaths); err != nil {
		return err
	}
	return nil
}

func DefaultNetworkConfig() NetworkConfig {
	return NetworkConfig{compressionEnabled: true}
}

func NewNetworkConfig(compressionEnabled bool) NetworkConfig {
	return NetworkConfig{compressionEnabled: compressionEnabled}
}

func (c NetworkConfig) CompressionEnabled() bool {
	return c.compressionEnabled
}

func requireTLSKeyPair(section, certPath, keyPath string, required bool) error {
	certSet := strings.TrimSpace(certPath) != ""
	keySet := strings.TrimSpace(keyPath) != ""
	if required && !certSet && !keySet {
		return fmt.Errorf("%s.tls_cert_file_path and %s.tls_key_file_path are required", section, section)
	}
	if certSet != keySet {
		return fmt.Errorf("%s.tls_cert_file_path and %s.tls_key_file_path must be configured together", section, section)
	}
	return nil
}

func validatePaths(field string, paths []string) error {
	for _, path := range paths {
		if strings.TrimSpace(path) == "" {
			return fmt.Errorf("%s must not contain empty paths", field)
		}
	}
	return nil
}

func resolvePath(baseDir, path string) string {
	if path == "" || filepath.IsAbs(path) || baseDir == "" {
		return path
	}
	return filepath.Clean(filepath.Join(baseDir, path))
}
