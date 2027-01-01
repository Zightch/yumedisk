package config

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"yumedisk/server/internal/auth"
)

func TestLoadOrInitStorerCreatesTemplateOnFirstRun(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	configPath := filepath.Join(tempDir, "config.toml")

	var output bytes.Buffer
	cfg, initialized, err := LoadOrInitStorer(configPath, &output)
	if err != nil {
		t.Fatalf("LoadOrInitStorer returned error: %v", err)
	}
	if !initialized {
		t.Fatal("expected first run to initialize config")
	}

	if cfg.Role != StorerRoleStorer {
		t.Fatalf("unexpected role: %q", cfg.Role)
	}
	if cfg.StorageFilePath != "" || cfg.RamSizeMB != 0 {
		t.Fatalf("template should leave storage unselected: file=%q ram=%d", cfg.StorageFilePath, cfg.RamSizeMB)
	}
	if cfg.StorageFileFormat != DefaultStorageFileFormat {
		t.Fatalf("template storage_file_format = %q, want %q", cfg.StorageFileFormat, DefaultStorageFileFormat)
	}
	if !cfg.StorageMmap {
		t.Fatal("template should enable storage mmap by default")
	}
	rwMaterial, err := auth.ParseClaimCode(cfg.ClaimCodeRW)
	if err != nil {
		t.Fatalf("generated claim_code_rw is invalid: %v", err)
	}
	roMaterial, err := auth.ParseClaimCode(cfg.ClaimCodeRO)
	if err != nil {
		t.Fatalf("generated claim_code_ro is invalid: %v", err)
	}
	if rwMaterial.DiskID == roMaterial.DiskID {
		t.Fatal("generated claim codes must derive different disk ids")
	}

	saved, err := os.ReadFile(configPath)
	if err != nil {
		t.Fatalf("read generated config: %v", err)
	}
	savedText := string(saved)
	for _, want := range []string{
		`role = "storer"`,
		`storage_file_path = ""`,
		`storage_file_format = "AUTO"`,
		`# ram_size = 1024`,
		`storage_mmap = true`,
		`[whole]`,
		`[storer]`,
		`[network]`,
		`compression_enabled = true`,
		`claim_code_rw = "`,
		`claim_code_ro = "`,
	} {
		if !strings.Contains(savedText, want) {
			t.Fatalf("generated config missing %q: %s", want, savedText)
		}
	}

	printed := output.String()
	if !strings.Contains(printed, "claim_code_rw = ") || !strings.Contains(printed, "claim_code_ro = ") {
		t.Fatalf("expected init output to print both claim codes, got: %q", printed)
	}
	if !strings.Contains(printed, "配置文件已就绪，你可以先对其进行配置，程序退出") {
		t.Fatalf("expected init completion message, got: %q", printed)
	}
}

func TestStorerConfigRequiresExactlyOneStorageBackend(t *testing.T) {
	t.Parallel()

	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	base := StorerConfig{
		Role:        StorerRoleWhole,
		ClaimCodeRW: claimCode,
		Whole:       StorerWholeConfig{ListenAddr: DefaultWholeListenAddr},
		Network:     DefaultNetworkConfig(),
	}

	both := base
	both.StorageFilePath = "data/disk.img"
	both.RamSizeMB = 64
	if err := both.Validate(); err == nil || !strings.Contains(err.Error(), "exactly one of storage_file_path or ram_size") {
		t.Fatalf("expected both-storage rejection, got %v", err)
	}

	neither := base
	if err := neither.Validate(); err == nil || !strings.Contains(err.Error(), "exactly one of storage_file_path or ram_size") {
		t.Fatalf("expected missing-storage rejection, got %v", err)
	}

	ramOnly := base
	ramOnly.RamSizeMB = 64
	if err := ramOnly.Validate(); err != nil {
		t.Fatalf("ram-only config should validate: %v", err)
	}
	if got, err := ramOnly.RamSizeBytes(); err != nil || got != 64*1024*1024 {
		t.Fatalf("ram bytes = %d, %v; want 64 MiB", got, err)
	}
	if ramOnly.StorageDescription() != "ram:64MB" {
		t.Fatalf("storage description = %q", ramOnly.StorageDescription())
	}
}

func TestLoadOrInitStorerDoesNotRewriteExistingInvalidConfig(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "config.toml")
	original := []byte("role = \"storer\"\nstorage_file_path = \"\"\n")
	if err := os.WriteFile(path, original, 0o644); err != nil {
		t.Fatal(err)
	}

	var output bytes.Buffer
	if _, initialized, err := LoadOrInitStorer(path, &output); err == nil {
		t.Fatal("existing invalid config should fail to load, not reinitialize")
	} else if initialized {
		t.Fatal("existing config must not be reported as first run")
	}
	saved, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(saved, original) {
		t.Fatalf("existing config was rewritten: %s", saved)
	}
	if output.Len() != 0 {
		t.Fatalf("existing config should not print initialization output: %q", output.String())
	}
}

func TestLoadOrInitStorerUsesExistingConfigWithoutReprintingClaimCodes(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	configPath := filepath.Join(tempDir, "config.toml")
	claimCodeRW, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}
	claimCodeRO, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim_code_ro: %v", err)
	}

	cfg := StorerConfig{
		Role:            StorerRoleWhole,
		StorageFilePath: "data/existing.img",
		ClaimCodeRW:     claimCodeRW,
		ClaimCodeRO:     claimCodeRO,
		Whole: StorerWholeConfig{
			ListenAddr:      "127.0.0.1:9736",
			TLSCertFilePath: "server.crt",
			TLSKeyFilePath:  "server.key",
		},
		Storer: StorerRemoteConfig{
			GatewayAddr: DefaultStorerGatewayAddr,
		},
		Network: DefaultNetworkConfig(),
	}
	if err := SaveStorer(configPath, cfg); err != nil {
		t.Fatalf("save config: %v", err)
	}
	cfg.configDir = tempDir
	cfg.Storer.TLSCAFilePaths = []string{}

	var output bytes.Buffer
	loaded, initialized, err := LoadOrInitStorer(configPath, &output)
	if err != nil {
		t.Fatalf("LoadOrInitStorer returned error: %v", err)
	}
	if initialized {
		t.Fatal("expected existing config to skip initialization")
	}
	if !reflect.DeepEqual(loaded, cfg) {
		t.Fatalf("loaded config mismatch: got %+v want %+v", loaded, cfg)
	}
	if output.Len() != 0 {
		t.Fatalf("expected no claim code output on existing config, got: %q", output.String())
	}
}

func TestLoadStorerParsesSectionedRoleConfigWithInlineComments(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	configPath := filepath.Join(tempDir, "config.toml")
	claimCodeRW, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}
	claimCodeRO, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim_code_ro: %v", err)
	}

	content := strings.Join([]string{
		`role = "storer" # whole | storer`,
		`storage_file_path = "data/disk.img"`,
		`claim_code_rw = "` + claimCodeRW + `"`,
		`claim_code_ro = "` + claimCodeRO + `"`,
		``,
		`[whole]`,
		`listen_addr = "127.0.0.1:9736"`,
		``,
		`[storer]`,
		`gateway_addr = "127.0.0.1:9836"`,
		`gateway_token = "dev-gateway-token"`,
		``,
		`[network]`,
		`compression_enabled = false`,
		``,
	}, "\n")
	if err := os.WriteFile(configPath, []byte(content), 0o644); err != nil {
		t.Fatalf("write config: %v", err)
	}

	cfg, err := LoadStorer(configPath)
	if err != nil {
		t.Fatalf("LoadStorer returned error: %v", err)
	}

	if cfg.Role != StorerRoleStorer {
		t.Fatalf("unexpected role: %q", cfg.Role)
	}
	if cfg.Storer.GatewayAddr != "127.0.0.1:9836" {
		t.Fatalf("unexpected gateway addr: %q", cfg.Storer.GatewayAddr)
	}
	if cfg.Storer.GatewayToken != "dev-gateway-token" {
		t.Fatalf("unexpected gateway token: %q", cfg.Storer.GatewayToken)
	}
	if cfg.ClaimCodeRW != claimCodeRW {
		t.Fatalf("unexpected claim_code_rw: %q", cfg.ClaimCodeRW)
	}
	if cfg.ClaimCodeRO != claimCodeRO {
		t.Fatalf("unexpected claim_code_ro: %q", cfg.ClaimCodeRO)
	}
	if cfg.Network.CompressionEnabled() {
		t.Fatal("expected network compression to be disabled")
	}
	if !cfg.StorageMmap {
		t.Fatal("expected storage mmap to default to true when omitted")
	}
}

func TestLoadStorerParsesDisabledStorageMmap(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "config.toml")
	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	content := strings.Join([]string{
		`role = "storer"`,
		`storage_file_path = "disk.img"`,
		`storage_mmap = false`,
		`claim_code_rw = "` + claimCode + `"`,
		``,
		`[storer]`,
		`gateway_addr = "127.0.0.1:9836"`,
		`gateway_token = "token"`,
	}, "\n")
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}

	cfg, err := LoadStorer(path)
	if err != nil {
		t.Fatalf("LoadStorer returned error: %v", err)
	}
	if cfg.StorageMmap {
		t.Fatal("expected storage_mmap=false")
	}
}

func TestSaveStorerPersistsStorageMmapFlag(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "config.toml")
	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	cfg := StorerConfig{
		Role:            StorerRoleWhole,
		StorageFilePath: "disk.img",
		StorageMmap:     false,
		ClaimCodeRW:     claimCode,
		Whole:           StorerWholeConfig{ListenAddr: DefaultWholeListenAddr},
		Network:         DefaultNetworkConfig(),
	}
	if err := SaveStorer(path, cfg); err != nil {
		t.Fatalf("save config: %v", err)
	}
	loaded, err := LoadStorer(path)
	if err != nil {
		t.Fatalf("load config: %v", err)
	}
	if loaded.StorageMmap {
		t.Fatal("expected storage_mmap=false after reload")
	}
}

func TestLoadStorerParsesRamSize(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "config.toml")
	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	content := strings.Join([]string{
		`role = "storer"`,
		`ram_size = 8`,
		`claim_code_rw = "` + claimCode + `"`,
		``,
		`[storer]`,
		`gateway_addr = "127.0.0.1:9836"`,
		`gateway_token = "token"`,
		`tls_enabled = false`,
	}, "\n")
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}

	cfg, err := LoadStorer(path)
	if err != nil {
		t.Fatalf("LoadStorer returned error: %v", err)
	}
	if cfg.StorageFilePath != "" || cfg.RamSizeMB != 8 {
		t.Fatalf("storage = %q, ram = %d; want empty file and 8 MiB", cfg.StorageFilePath, cfg.RamSizeMB)
	}
	if cfg.StorageDescription() != "ram:8MB" {
		t.Fatalf("storage description = %q", cfg.StorageDescription())
	}
	if got, err := cfg.RamSizeBytes(); err != nil || got != 8*1024*1024 {
		t.Fatalf("ram bytes = %d, %v", got, err)
	}
}

func TestStorerConfigValidateRejectsDuplicateDiskIDs(t *testing.T) {
	t.Parallel()

	claimCodeRW, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}

	cfg := StorerConfig{
		Role:            StorerRoleWhole,
		StorageFilePath: "data/disk.img",
		ClaimCodeRW:     claimCodeRW,
		ClaimCodeRO:     claimCodeRW,
		Whole: StorerWholeConfig{
			ListenAddr:      DefaultWholeListenAddr,
			TLSCertFilePath: "server.crt",
			TLSKeyFilePath:  "server.key",
		},
		Network: DefaultNetworkConfig(),
	}
	err = cfg.Validate()
	if err == nil {
		t.Fatal("expected duplicate disk ids to fail validation")
	}
	if !strings.Contains(err.Error(), "claim_code_ro must derive a different disk_id") {
		t.Fatalf("unexpected error: %v", err)
	}
}

func TestSaveStorerPersistsNetworkCompressionFlag(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	configPath := filepath.Join(tempDir, "config.toml")
	claimCodeRW, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim_code_rw: %v", err)
	}

	cfg := StorerConfig{
		Role:            StorerRoleWhole,
		StorageFilePath: "data/network.img",
		ClaimCodeRW:     claimCodeRW,
		Whole: StorerWholeConfig{
			ListenAddr:      DefaultWholeListenAddr,
			TLSCertFilePath: "server.crt",
			TLSKeyFilePath:  "server.key",
		},
		Storer:  StorerRemoteConfig{TLSEnabled: true},
		Network: NewNetworkConfig(false),
	}
	if err := SaveStorer(configPath, cfg); err != nil {
		t.Fatalf("save config: %v", err)
	}

	loaded, err := LoadStorer(configPath)
	if err != nil {
		t.Fatalf("load config: %v", err)
	}
	if loaded.Network.CompressionEnabled() {
		t.Fatal("expected compression_enabled=false after reload")
	}
	if !loaded.Storer.TLSEnabled {
		t.Fatal("expected tls_enabled=true after reload")
	}
}

func TestSaveStorerPersistsRamSize(t *testing.T) {
	t.Parallel()

	path := filepath.Join(t.TempDir(), "config.toml")
	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	cfg := StorerConfig{
		Role:        StorerRoleWhole,
		RamSizeMB:   4,
		ClaimCodeRW: claimCode,
		Whole:       StorerWholeConfig{ListenAddr: DefaultWholeListenAddr},
		Network:     DefaultNetworkConfig(),
	}
	if err := SaveStorer(path, cfg); err != nil {
		t.Fatalf("save config: %v", err)
	}
	loaded, err := LoadStorer(path)
	if err != nil {
		t.Fatalf("load config: %v", err)
	}
	if loaded.StorageFilePath != "" || loaded.RamSizeMB != 4 {
		t.Fatalf("storage = %q, ram = %d; want empty file and 4 MiB", loaded.StorageFilePath, loaded.RamSizeMB)
	}
}

func TestLoadOrInitGatewayCreatesConfigOnFirstRun(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	configPath := filepath.Join(tempDir, "config.toml")

	var output bytes.Buffer
	cfg, initialized, err := LoadOrInitGateway(configPath, &output)
	if err != nil {
		t.Fatalf("LoadOrInitGateway returned error: %v", err)
	}
	if !initialized {
		t.Fatal("expected first run to initialize gateway config")
	}

	if cfg.Client.ListenAddr != DefaultGatewayClientListenAddr {
		t.Fatalf("unexpected client listen addr: %q", cfg.Client.ListenAddr)
	}
	if cfg.Storer.ListenAddr != DefaultGatewayStorerListenAddr {
		t.Fatalf("unexpected storer listen addr: %q", cfg.Storer.ListenAddr)
	}
	if strings.TrimSpace(cfg.Storer.GatewayToken) == "" {
		t.Fatal("expected generated gateway token")
	}
	if cfg.Client.TLSCertFilePath != "" || cfg.Client.TLSKeyFilePath != "" {
		t.Fatal("gateway TLS should start empty")
	}

	saved, err := os.ReadFile(configPath)
	if err != nil {
		t.Fatalf("read generated gateway config: %v", err)
	}
	savedText := string(saved)
	if !strings.Contains(savedText, `[client]`) || !strings.Contains(savedText, `[storer]`) {
		t.Fatalf("generated gateway config missing sections: %s", savedText)
	}
	if !strings.Contains(savedText, `gateway_token = "`) {
		t.Fatalf("generated gateway config missing token: %s", savedText)
	}
	if !strings.Contains(output.String(), "gateway_token = ") {
		t.Fatalf("expected init output to print gateway token once, got: %q", output.String())
	}
	if !strings.Contains(output.String(), "配置文件已就绪，你可以先对其进行配置，程序退出") {
		t.Fatalf("expected init completion message, got: %q", output.String())
	}
}

func TestConfigPathForExecutable(t *testing.T) {
	t.Parallel()

	executable := filepath.Join("runtime", "bin", "storer.exe")
	want := filepath.Join("runtime", "bin", "config.toml")
	got := ConfigPathForExecutable(executable)
	if got != want {
		t.Fatalf("config path mismatch: got %q want %q", got, want)
	}
}

func TestResolveConfigPathPrefersExplicitPath(t *testing.T) {
	t.Parallel()

	want := filepath.Join("data", "custom.toml")
	got, err := ResolveConfigPath(want)
	if err != nil {
		t.Fatalf("ResolveConfigPath returned error: %v", err)
	}
	if got != want {
		t.Fatalf("config path mismatch: got %q want %q", got, want)
	}
}

func TestResolveConfigPathFallsBackToExecutable(t *testing.T) {
	t.Parallel()

	got, err := ResolveConfigPath("")
	if err != nil {
		t.Fatalf("ResolveConfigPath returned error: %v", err)
	}
	exePath, err := os.Executable()
	if err != nil {
		t.Fatalf("os.Executable returned error: %v", err)
	}
	if want := ConfigPathForExecutable(exePath); got != want {
		t.Fatalf("config path mismatch: got %q want %q", got, want)
	}
}

func TestGatewayTLSConfigArrayRoundTripAndRelativeResolution(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	path := filepath.Join(dir, "config.toml")
	cfg := GatewayConfig{
		Client: GatewayClientConfig{
			ListenAddr:      DefaultGatewayClientListenAddr,
			TLSCertFilePath: "certs/client.crt",
			TLSKeyFilePath:  "certs/client.key",
		},
		Storer: GatewayStorerConfig{
			ListenAddr:      DefaultGatewayStorerListenAddr,
			GatewayToken:    "gateway-token",
			TLSCertFilePath: "certs/storer.crt",
			TLSKeyFilePath:  "certs/storer.key",
			TLSCAFilePaths:  []string{"ca/one.pem", "ca/two.pem"},
		},
	}
	if err := SaveGateway(path, cfg); err != nil {
		t.Fatalf("save gateway: %v", err)
	}
	loaded, err := LoadGateway(path)
	if err != nil {
		t.Fatalf("load gateway: %v", err)
	}
	if !reflect.DeepEqual(loaded.Storer.TLSCAFilePaths, cfg.Storer.TLSCAFilePaths) {
		t.Fatalf("CA paths mismatch: got %v want %v", loaded.Storer.TLSCAFilePaths, cfg.Storer.TLSCAFilePaths)
	}
	want := filepath.Join(dir, "ca", "one.pem")
	if got := loaded.ResolveTLSPath(loaded.Storer.TLSCAFilePaths[0]); got != want {
		t.Fatalf("resolved CA path: got %q want %q", got, want)
	}
	if loaded.Storer.TLSCAFilePaths[0] != "ca/one.pem" {
		t.Fatalf("raw CA path was mutated: %q", loaded.Storer.TLSCAFilePaths[0])
	}
}

func TestLoadGatewayParsesMultilineTLSCAArray(t *testing.T) {
	t.Parallel()
	path := filepath.Join(t.TempDir(), "config.toml")
	content := `[client]
listen_addr = "127.0.0.1:9736"
tls_cert_file_path = "client.crt"
tls_key_file_path = "client.key"

[storer]
listen_addr = "127.0.0.1:9836"
gateway_token = "token"
tls_cert_file_path = "storer.crt"
tls_key_file_path = "storer.key"
tls_ca_file_paths = [
  "one.pem",
  "two.pem", # accepted TOML comment
]
`
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	cfg, err := LoadGateway(path)
	if err != nil {
		t.Fatalf("load gateway: %v", err)
	}
	if !reflect.DeepEqual(cfg.Storer.TLSCAFilePaths, []string{"one.pem", "two.pem"}) {
		t.Fatalf("unexpected CA paths: %v", cfg.Storer.TLSCAFilePaths)
	}
}

func TestRejectsCAConfigurationOnClientFacingSections(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	gatewayPath := filepath.Join(dir, "gateway.toml")
	gatewayContent := `[client]
tls_ca_file_paths = []
[storer]
gateway_token = "token"
`
	if err := os.WriteFile(gatewayPath, []byte(gatewayContent), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := LoadGateway(gatewayPath); err == nil || !strings.Contains(err.Error(), "client.tls_ca_file_paths") {
		t.Fatalf("expected gateway client CA rejection, got %v", err)
	}

	storerPath := filepath.Join(dir, "storer.toml")
	claimCode, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	storerContent := `role = "whole"
storage_file_path = "disk.img"
claim_code_rw = "` + claimCode + `"
[whole]
tls_ca_file_paths = []
`
	if err := os.WriteFile(storerPath, []byte(storerContent), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := LoadStorer(storerPath); err == nil || !strings.Contains(err.Error(), "whole.tls_ca_file_paths") {
		t.Fatalf("expected whole CA rejection, got %v", err)
	}
}
