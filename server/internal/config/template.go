package config

import (
	"crypto/rand"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"yumedisk/server/internal/auth"
)

func createStorerTemplate(path string, stdout io.Writer) (StorerConfig, error) {
	claimCodeRW, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		return StorerConfig{}, fmt.Errorf("generate claim_code_rw: %w", err)
	}
	claimCodeRO, err := auth.GenerateClaimCode(DefaultClaimSecretLen)
	if err != nil {
		return StorerConfig{}, fmt.Errorf("generate claim_code_ro: %w", err)
	}

	cfg := StorerConfig{
		Role:              StorerRoleStorer,
		StorageFileFormat: DefaultStorageFileFormat,
		StorageMmap:       true,
		ClaimCodeRW:       claimCodeRW,
		ClaimCodeRO:       claimCodeRO,
		Whole: StorerWholeConfig{
			ListenAddr: DefaultWholeListenAddr,
		},
		Storer: StorerRemoteConfig{
			GatewayAddr: DefaultStorerGatewayAddr,
		},
		Network: DefaultNetworkConfig(),
	}
	if err := writeStorerTemplate(path, cfg); err != nil {
		return StorerConfig{}, err
	}
	cfg.configDir = filepath.Dir(path)

	fmt.Fprintf(stdout, "claim_code_rw = %s\nclaim_code_ro = %s\n", cfg.ClaimCodeRW, cfg.ClaimCodeRO)
	fmt.Fprintln(stdout, "配置文件已就绪，你可以先对其进行配置，程序退出")
	return cfg, nil
}

func writeStorerTemplate(path string, cfg StorerConfig) error {
	content := fmt.Sprintf(`role = %q                    # 运行模式: whole 或 storer
storage_file_path = %q             # 存储文件路径（需为已初始化的非零大小文件）
storage_file_format = %q                # 文件盘格式；AUTO 按扩展名选择，raw 为内置格式
# ram_size = 1024                  # 内存盘大小，单位 MB；与 storage_file_path 互斥
storage_mmap = %t                  # 文件盘使用内存映射；设为 false 时改用普通文件读写
claim_code_rw = %q
claim_code_ro = %q

[whole]
listen_addr = %q
tls_cert_file_path = ""
tls_key_file_path = ""

[storer]
gateway_addr = %q
gateway_token = ""
tls_enabled = false
tls_cert_file_path = ""
tls_key_file_path = ""
tls_ca_file_paths = []

[network]
compression_enabled = true
`,
		string(cfg.Role),
		cfg.StorageFilePath,
		cfg.StorageFileFormat,
		cfg.StorageMmap,
		cfg.ClaimCodeRW,
		cfg.ClaimCodeRO,
		cfg.Whole.ListenAddr,
		cfg.Storer.GatewayAddr,
	)
	return writeConfig(path, content)
}

func createGatewayTemplate(path string, stdout io.Writer) (GatewayConfig, error) {
	gatewayToken, err := generateRandomSecret(DefaultGatewayTokenLen)
	if err != nil {
		return GatewayConfig{}, fmt.Errorf("generate gateway token: %w", err)
	}

	cfg := GatewayConfig{
		Client: GatewayClientConfig{
			ListenAddr: DefaultGatewayClientListenAddr,
		},
		Storer: GatewayStorerConfig{
			ListenAddr:   DefaultGatewayStorerListenAddr,
			GatewayToken: gatewayToken,
		},
	}
	if err := writeGatewayTemplate(path, cfg); err != nil {
		return GatewayConfig{}, err
	}
	cfg.configDir = filepath.Dir(path)

	fmt.Fprintf(stdout, "gateway_token = %s\n", cfg.Storer.GatewayToken)
	fmt.Fprintln(stdout, "配置文件已就绪，你可以先对其进行配置，程序退出")
	return cfg, nil
}

func writeGatewayTemplate(path string, cfg GatewayConfig) error {
	content := fmt.Sprintf(`[client]
listen_addr = %q
tls_cert_file_path = ""
tls_key_file_path = ""

[storer]
listen_addr = %q
gateway_token = %q
tls_cert_file_path = ""
tls_key_file_path = ""
tls_ca_file_paths = []
`,
		cfg.Client.ListenAddr,
		cfg.Storer.ListenAddr,
		cfg.Storer.GatewayToken,
	)
	return writeConfig(path, content)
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

func writeConfig(path, content string) error {
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		return fmt.Errorf("create config directory: %w", err)
	}
	if err := os.WriteFile(path, []byte(content), 0644); err != nil {
		return fmt.Errorf("write config file: %w", err)
	}
	return nil
}
