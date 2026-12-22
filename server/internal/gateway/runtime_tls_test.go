package gateway

import (
	"context"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/testtls"
)

func newGatewayRuntimeForTest(t testing.TB, cfg config.GatewayConfig) (*Runtime, *bootstrap.ClientTLSRuntime) {
	t.Helper()
	bundle, err := testtls.New()
	if err != nil {
		t.Fatal(err)
	}
	clientServer, err := bootstrap.NewServerTLSRuntimeForTest(bundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	storerServer, err := bootstrap.NewServerTLSRuntimeForTest(bundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	clientTLS, err := bootstrap.NewClientTLSRuntimeForTest(bundle.ClientConfig(false), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	runtime, err := NewRuntimeWithTLS(cfg, clientServer, storerServer)
	if err != nil {
		t.Fatal(err)
	}
	return runtime, clientTLS
}

func connectGatewayTestTLS(t testing.TB, runtime *bootstrap.ClientTLSRuntime, conn net.Conn) net.Conn {
	t.Helper()
	secure, err := runtime.Connect(context.Background(), conn)
	if err != nil {
		t.Fatalf("connect test tls: %v", err)
	}
	return secure
}
