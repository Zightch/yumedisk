package main

import (
	"context"
	"flag"
	"log"
	"os"
	"os/signal"
	"syscall"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/gateway"
)

func main() {
	tlsCert := flag.String("tls-cert", "", "TLS server certificate PEM file")
	tlsKey := flag.String("tls-key", "", "TLS server private key PEM file")
	flag.Parse()

	configPath, err := config.ExecutableConfigPath()
	if err != nil {
		log.Fatalf("resolve config path: %v", err)
	}

	cfg, initialized, err := config.LoadOrInitGateway(configPath, os.Stdin, os.Stdout)
	if err != nil {
		log.Fatalf("load config: %v", err)
	}
	if initialized {
		log.Printf("initialized gateway config at %s", configPath)
	}

	tlsRuntime, err := bootstrap.LoadServerTLSRuntime(*tlsCert, *tlsKey)
	if err != nil {
		log.Fatalf("load client TLS runtime: %v", err)
	}
	runtime, err := gateway.NewRuntimeWithClientTLS(cfg, tlsRuntime)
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
