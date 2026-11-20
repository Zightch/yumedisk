package main

import (
	"context"
	"errors"
	"flag"
	"log"
	"os"
	"os/signal"
	"syscall"

	"yumedisk/server/internal/config"
	"yumedisk/server/internal/storer"
	storegateway "yumedisk/server/internal/storer/gateway"
)

func main() {
	log.SetOutput(os.Stdout)
	configPathFlag := flag.String(
		"c",
		"",
		"config file path (default: config.toml beside the executable)",
	)
	flag.Parse()

	configPath, err := config.ResolveConfigPath(*configPathFlag)
	if err != nil {
		log.Fatalf("resolve config path: %v", err)
	}
	cfg, initialized, err := config.LoadOrInitStorer(configPath, os.Stdout)
	if err != nil {
		log.Fatalf("load config: %v", err)
	}
	if initialized {
		return
	}

	log.Printf("network compression_enabled=%t", cfg.Network.CompressionEnabled())
	diskIDRW, err := cfg.DiskIDRW()
	if err != nil {
		log.Fatalf("resolve disk_id_rw: %v", err)
	}
	diskIDRO := "ro_disabled"
	if value, ok, err := cfg.DiskIDRO(); err != nil {
		log.Fatalf("resolve disk_id_ro: %v", err)
	} else if ok {
		diskIDRO = value
	}

	stopWireStats := func() {}
	if path := os.Getenv("YUMEDISK_WIRE_STATS"); path != "" {
		stop, err := storegateway.StartWireStats(path)
		if err != nil {
			log.Fatalf("start wire stats: %v", err)
		}
		stopWireStats = stop
	}
	defer stopWireStats()

	runtime, err := storer.NewRoleRuntime(cfg)
	if err != nil {
		log.Fatalf("create runtime: %v", err)
	}
	defer func() {
		if err := runtime.Close(); err != nil {
			log.Printf("close runtime: %v", err)
		}
	}()

	switch runtime.Role() {
	case config.StorerRoleWhole:
		log.Printf(
			"whole runtime ready: addr=%s disk_id_rw=%s disk_id_ro=%s backend=%s",
			runtime.ListenAddr(),
			diskIDRW,
			diskIDRO,
			runtime.StoragePath(),
		)
	case config.StorerRoleStorer:
		log.Printf(
			"storer runtime ready: gateway_addr=%s disk_id_rw=%s disk_id_ro=%s backend=%s",
			runtime.GatewayAddr(),
			diskIDRW,
			diskIDRO,
			runtime.StoragePath(),
		)
	default:
		log.Fatalf("unsupported runtime role: %s", runtime.Role())
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	if err := runtime.Run(ctx); err != nil {
		if errors.Is(err, storer.ErrStorerBootstrapFatal) {
			log.Fatalf("疑似不是正常的 gateway，进程已退出: %v", err)
		}
		log.Fatalf("run runtime: %v", err)
	}
}
