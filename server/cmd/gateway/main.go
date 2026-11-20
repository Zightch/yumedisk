package main

import (
	"context"
	"flag"
	"log"
	"os"
	"os/signal"
	"syscall"

	"yumedisk/server/internal/config"
	"yumedisk/server/internal/gateway"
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

	cfg, initialized, err := config.LoadOrInitGateway(configPath, os.Stdout)
	if err != nil {
		log.Fatalf("load config: %v", err)
	}
	if initialized {
		return
	}

	runtime, err := gateway.NewRuntime(cfg)
	if err != nil {
		log.Fatalf("create gateway runtime: %v", err)
	}

	log.Printf(
		"gateway runtime ready: client_addr=%s storer_addr=%s",
		cfg.Client.ListenAddr,
		cfg.Storer.ListenAddr,
	)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	if err := runtime.Run(ctx); err != nil {
		log.Fatalf("run gateway runtime: %v", err)
	}
}
