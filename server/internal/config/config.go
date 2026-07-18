package config

import (
	"bufio"
	"crypto/rand"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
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
	compressionEnabled  bool
	compressionExplicit bool
}

type StorerConfig struct {
	Role            StorerRole
	StorageFilePath string
	ClaimCodeRW     string
	ClaimCodeRO     string
	Whole           StorerWholeConfig
	Storer          StorerRemoteConfig
	Network         NetworkConfig
	configDir       string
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

func ExecutableConfigPath() (string, error) {
	exePath, err := os.Executable()
	if err != nil {
		return "", fmt.Errorf("resolve executable path: %w", err)
	}
	return ConfigPathForExecutable(exePath), nil
}

func ConfigPathForExecutable(exePath string) string {
	return filepath.Join(filepath.Dir(exePath), DefaultConfigFileName)
}

func LoadOrInitStorer(path string, stdin io.Reader, stdout io.Writer) (StorerConfig, bool, error) {
	cfg, err := LoadStorer(path)
	if err == nil {
		return cfg, false, nil
	}
	if !errors.Is(err, fs.ErrNotExist) {
		return StorerConfig{}, false, err
	}

	cfg, err = promptAndCreateStorer(path, stdin, stdout)
	if err != nil {
		return StorerConfig{}, false, err
	}
	return cfg, true, nil
}

func LoadOrInitGateway(path string, stdin io.Reader, stdout io.Writer) (GatewayConfig, bool, error) {
	cfg, err := LoadGateway(path)
	if err == nil {
		return cfg, false, nil
	}
	if !errors.Is(err, fs.ErrNotExist) {
		return GatewayConfig{}, false, err
	}

	cfg, err = promptAndCreateGateway(path, stdin, stdout)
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
		Role:            StorerRole(getString(values, "role", "")),
		StorageFilePath: getString(values, "storage_file_path", ""),
		ClaimCodeRW:     getString(values, "claim_code_rw", ""),
		ClaimCodeRO:     getString(values, "claim_code_ro", ""),
		Whole: StorerWholeConfig{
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

func SaveStorer(path string, cfg StorerConfig) error {
	if err := cfg.Validate(); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return fmt.Errorf("create config directory: %w", err)
	}

	content := fmt.Sprintf(
		"role = %q\nstorage_file_path = %q\nclaim_code_rw = %q\nclaim_code_ro = %q\n\n[whole]\nlisten_addr = %q\ntls_cert_file_path = %q\ntls_key_file_path = %q\n\n[storer]\ngateway_addr = %q\ngateway_token = %q\ntls_enabled = %t\ntls_cert_file_path = %q\ntls_key_file_path = %q\ntls_ca_file_paths = %s\n\n[network]\ncompression_enabled = %t\n",
		string(cfg.Role),
		cfg.StorageFilePath,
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
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		return fmt.Errorf("write config file: %w", err)
	}
	return nil
}

func SaveGateway(path string, cfg GatewayConfig) error {
	if err := cfg.Validate(); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return fmt.Errorf("create config directory: %w", err)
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
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		return fmt.Errorf("write config file: %w", err)
	}
	return nil
}

func (c StorerConfig) Validate() error {
	switch c.Role {
	case StorerRoleWhole, StorerRoleStorer:
	default:
		return fmt.Errorf("invalid role: %q", c.Role)
	}

	if strings.TrimSpace(c.StorageFilePath) == "" {
		return errors.New("storage_file_path must not be empty")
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
	return NetworkConfig{}
}

func NewNetworkConfig(compressionEnabled bool) NetworkConfig {
	if compressionEnabled {
		return NetworkConfig{}
	}
	return NetworkConfig{
		compressionEnabled:  false,
		compressionExplicit: true,
	}
}

func (c NetworkConfig) CompressionEnabled() bool {
	if !c.compressionExplicit {
		return true
	}
	return c.compressionEnabled
}

func promptAndCreateStorer(path string, stdin io.Reader, stdout io.Writer) (StorerConfig, error) {
	reader := bufio.NewReader(stdin)

	roleText, err := promptLine(reader, stdout, "role", string(StorerRoleWhole))
	if err != nil {
		return StorerConfig{}, err
	}
	role := StorerRole(roleText)
	if role != StorerRoleWhole && role != StorerRoleStorer {
		return StorerConfig{}, fmt.Errorf("invalid role: %q", role)
	}

	storageFilePath, err := promptLine(reader, stdout, "storage_file_path", "data/disk.img")
	if err != nil {
		return StorerConfig{}, err
	}

	claimCodeRW, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		return StorerConfig{}, fmt.Errorf("generate claim_code_rw: %w", err)
	}

	cfg := StorerConfig{
		Role:            role,
		StorageFilePath: storageFilePath,
		ClaimCodeRW:     claimCodeRW,
		Whole: StorerWholeConfig{
			ListenAddr: DefaultWholeListenAddr,
		},
		Storer: StorerRemoteConfig{
			GatewayAddr: DefaultStorerGatewayAddr,
		},
		Network: DefaultNetworkConfig(),
	}

	switch role {
	case StorerRoleWhole:
		cfg.Whole.ListenAddr, err = promptLine(reader, stdout, "whole.listen_addr", DefaultWholeListenAddr)
		if err != nil {
			return StorerConfig{}, err
		}
		cfg.Whole.TLSCertFilePath, err = promptRequiredLine(reader, stdout, "whole.tls_cert_file_path")
		if err != nil {
			return StorerConfig{}, err
		}
		cfg.Whole.TLSKeyFilePath, err = promptRequiredLine(reader, stdout, "whole.tls_key_file_path")
		if err != nil {
			return StorerConfig{}, err
		}
	case StorerRoleStorer:
		cfg.Storer.GatewayAddr, err = promptLine(reader, stdout, "storer.gateway_addr", DefaultStorerGatewayAddr)
		if err != nil {
			return StorerConfig{}, err
		}
		cfg.Storer.GatewayToken, err = promptRequiredLine(reader, stdout, "storer.gateway_token")
		if err != nil {
			return StorerConfig{}, err
		}
	}

	enableRO, err := promptYesNo(reader, stdout, "enable_read_only_export", false)
	if err != nil {
		return StorerConfig{}, err
	}
	if enableRO {
		cfg.ClaimCodeRO, err = auth.GenerateClaimCode(DefaultClaimSecretLen)
		if err != nil {
			return StorerConfig{}, fmt.Errorf("generate claim_code_ro: %w", err)
		}
	}

	if err := SaveStorer(path, cfg); err != nil {
		return StorerConfig{}, err
	}
	cfg.configDir = filepath.Dir(path)

	fmt.Fprintf(stdout, "generated claim_code_rw = %s\n", cfg.ClaimCodeRW)
	if strings.TrimSpace(cfg.ClaimCodeRO) != "" {
		fmt.Fprintf(stdout, "generated claim_code_ro = %s\n", cfg.ClaimCodeRO)
	}
	return cfg, nil
}

func promptAndCreateGateway(path string, stdin io.Reader, stdout io.Writer) (GatewayConfig, error) {
	reader := bufio.NewReader(stdin)

	clientListenAddr, err := promptLine(reader, stdout, "client.listen_addr", DefaultGatewayClientListenAddr)
	if err != nil {
		return GatewayConfig{}, err
	}
	storerListenAddr, err := promptLine(reader, stdout, "storer.listen_addr", DefaultGatewayStorerListenAddr)
	if err != nil {
		return GatewayConfig{}, err
	}
	clientTLSCert, err := promptRequiredLine(reader, stdout, "client.tls_cert_file_path")
	if err != nil {
		return GatewayConfig{}, err
	}
	clientTLSKey, err := promptRequiredLine(reader, stdout, "client.tls_key_file_path")
	if err != nil {
		return GatewayConfig{}, err
	}
	storerTLSCert, err := promptRequiredLine(reader, stdout, "storer.tls_cert_file_path")
	if err != nil {
		return GatewayConfig{}, err
	}
	storerTLSKey, err := promptRequiredLine(reader, stdout, "storer.tls_key_file_path")
	if err != nil {
		return GatewayConfig{}, err
	}
	gatewayToken, err := generateRandomSecret(DefaultGatewayTokenLen)
	if err != nil {
		return GatewayConfig{}, fmt.Errorf("generate gateway token: %w", err)
	}

	cfg := GatewayConfig{
		Client: GatewayClientConfig{
			ListenAddr:      clientListenAddr,
			TLSCertFilePath: clientTLSCert,
			TLSKeyFilePath:  clientTLSKey,
		},
		Storer: GatewayStorerConfig{
			ListenAddr:      storerListenAddr,
			GatewayToken:    gatewayToken,
			TLSCertFilePath: storerTLSCert,
			TLSKeyFilePath:  storerTLSKey,
		},
	}
	if err := SaveGateway(path, cfg); err != nil {
		return GatewayConfig{}, err
	}
	cfg.configDir = filepath.Dir(path)

	fmt.Fprintf(stdout, "generated gateway_token = %s\n", cfg.Storer.GatewayToken)
	return cfg, nil
}

func promptLine(reader *bufio.Reader, stdout io.Writer, key, fallback string) (string, error) {
	if _, err := fmt.Fprintf(stdout, "%s [%s]: ", key, fallback); err != nil {
		return "", err
	}
	line, err := reader.ReadString('\n')
	if err != nil && !errors.Is(err, io.EOF) {
		return "", err
	}
	line = strings.TrimSpace(line)
	if line == "" {
		return fallback, nil
	}
	return line, nil
}

func promptRequiredLine(reader *bufio.Reader, stdout io.Writer, key string) (string, error) {
	if _, err := fmt.Fprintf(stdout, "%s: ", key); err != nil {
		return "", err
	}
	line, err := reader.ReadString('\n')
	if err != nil && !errors.Is(err, io.EOF) {
		return "", err
	}
	line = strings.TrimSpace(line)
	if line == "" {
		return "", fmt.Errorf("%s must not be empty", key)
	}
	return line, nil
}

func promptYesNo(reader *bufio.Reader, stdout io.Writer, key string, fallback bool) (bool, error) {
	fallbackText := "n"
	if fallback {
		fallbackText = "y"
	}
	if _, err := fmt.Fprintf(stdout, "%s [%s]: ", key, fallbackText); err != nil {
		return false, err
	}
	line, err := reader.ReadString('\n')
	if err != nil && !errors.Is(err, io.EOF) {
		return false, err
	}
	line = strings.TrimSpace(strings.ToLower(line))
	if line == "" {
		return fallback, nil
	}
	switch line {
	case "y", "yes":
		return true, nil
	case "n", "no":
		return false, nil
	default:
		return false, fmt.Errorf("%s must be y/yes or n/no", key)
	}
}

func loadKeyValues(path string) (map[string]string, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}

	values, err := parseTOML(string(data))
	if err != nil {
		return nil, fmt.Errorf("parse %s: %w", path, err)
	}
	return values, nil
}

func parseTOML(content string) (map[string]string, error) {
	values := make(map[string]string)
	scanner := bufio.NewScanner(strings.NewReader(content))
	lineNo := 0
	section := ""

	for scanner.Scan() {
		lineNo++
		line := strings.TrimSpace(stripInlineComment(scanner.Text()))
		if line == "" {
			continue
		}

		if strings.HasPrefix(line, "[") {
			if !strings.HasSuffix(line, "]") {
				return nil, fmt.Errorf("line %d: invalid section header", lineNo)
			}
			section = strings.TrimSpace(line[1 : len(line)-1])
			if section == "" || strings.Contains(section, ".") {
				return nil, fmt.Errorf("line %d: invalid section name", lineNo)
			}
			continue
		}

		key, raw, ok := strings.Cut(line, "=")
		if !ok {
			return nil, fmt.Errorf("line %d: missing '='", lineNo)
		}
		key = strings.TrimSpace(key)
		raw = strings.TrimSpace(raw)
		if key == "" {
			return nil, fmt.Errorf("line %d: empty key", lineNo)
		}
		if strings.HasPrefix(raw, "[") {
			startLine := lineNo
			for !arrayValueComplete(raw) {
				if !scanner.Scan() {
					return nil, fmt.Errorf("line %d: unterminated array", startLine)
				}
				lineNo++
				raw += "\n" + strings.TrimSpace(stripInlineComment(scanner.Text()))
			}
		}

		fullKey := key
		if section != "" {
			fullKey = section + "." + key
		}
		values[fullKey] = raw
	}
	if err := scanner.Err(); err != nil {
		return nil, err
	}
	return values, nil
}

func stripInlineComment(line string) string {
	var builder strings.Builder
	inQuotes := false
	escaped := false

	for _, r := range line {
		switch {
		case escaped:
			builder.WriteRune(r)
			escaped = false
		case r == '\\' && inQuotes:
			builder.WriteRune(r)
			escaped = true
		case r == '"':
			builder.WriteRune(r)
			inQuotes = !inQuotes
		case r == '#' && !inQuotes:
			return builder.String()
		default:
			builder.WriteRune(r)
		}
	}
	return builder.String()
}

func getString(values map[string]string, key, fallback string) string {
	raw, ok := values[key]
	if !ok {
		return fallback
	}
	if unquoted, err := strconv.Unquote(raw); err == nil {
		return unquoted
	}
	return strings.TrimSpace(strings.Trim(raw, `"`))
}

func getUint32(values map[string]string, key string, fallback uint32) uint32 {
	raw, ok := values[key]
	if !ok {
		return fallback
	}
	value, err := strconv.ParseUint(strings.TrimSpace(raw), 10, 32)
	if err != nil {
		return fallback
	}
	return uint32(value)
}

func getBool(values map[string]string, key string) (bool, bool, error) {
	raw, ok := values[key]
	if !ok {
		return false, false, nil
	}
	value, err := strconv.ParseBool(strings.TrimSpace(raw))
	if err != nil {
		return false, false, fmt.Errorf("invalid %s: %w", key, err)
	}
	return value, true, nil
}

func getStringArray(values map[string]string, key string) ([]string, bool, error) {
	raw, ok := values[key]
	if !ok {
		return nil, false, nil
	}
	raw = strings.TrimSpace(raw)
	if len(raw) < 2 || raw[0] != '[' || raw[len(raw)-1] != ']' {
		return nil, false, fmt.Errorf("invalid %s: expected string array", key)
	}
	body := strings.TrimSpace(raw[1 : len(raw)-1])
	if body == "" {
		return []string{}, true, nil
	}

	var items []string
	for len(body) > 0 {
		body = strings.TrimSpace(body)
		if body == "" || body[0] != '"' {
			return nil, false, fmt.Errorf("invalid %s: expected quoted string", key)
		}
		end, escaped := -1, false
		for index := 1; index < len(body); index++ {
			switch {
			case escaped:
				escaped = false
			case body[index] == '\\':
				escaped = true
			case body[index] == '"':
				end = index
				index = len(body)
			}
		}
		if end < 0 {
			return nil, false, fmt.Errorf("invalid %s: unterminated string", key)
		}
		item, err := strconv.Unquote(body[:end+1])
		if err != nil {
			return nil, false, fmt.Errorf("invalid %s: %w", key, err)
		}
		items = append(items, item)
		body = strings.TrimSpace(body[end+1:])
		if body == "" {
			break
		}
		if body[0] != ',' {
			return nil, false, fmt.Errorf("invalid %s: expected comma", key)
		}
		body = strings.TrimSpace(body[1:])
		if body == "" {
			break
		}
	}
	return items, true, nil
}

func arrayValueComplete(raw string) bool {
	inQuotes, escaped := false, false
	depth := 0
	for _, char := range raw {
		switch {
		case escaped:
			escaped = false
		case char == '\\' && inQuotes:
			escaped = true
		case char == '"':
			inQuotes = !inQuotes
		case !inQuotes && char == '[':
			depth++
		case !inQuotes && char == ']':
			depth--
		}
	}
	return !inQuotes && depth == 0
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

func generateRandomSecret(length int) (string, error) {
	if length <= 0 {
		return "", fmt.Errorf("secret length must be > 0")
	}

	raw := make([]byte, length)
	if _, err := rand.Read(raw); err != nil {
		return "", err
	}

	out := make([]byte, length)
	for i, b := range raw {
		out[i] = randomSecretAlphabet[int(b)%len(randomSecretAlphabet)]
	}
	return string(out), nil
}
