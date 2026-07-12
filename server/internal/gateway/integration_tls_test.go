package gateway_test

import (
	"context"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/gateway"
	"yumedisk/server/internal/testtls"
)

var gatewayIntegrationTLSBundle = func() *testtls.Bundle {
	bundle, err := testtls.New()
	if err != nil {
		panic(err)
	}
	return bundle
}()

func newGatewayRuntimeForIntegration(t testing.TB, cfg config.GatewayConfig) (*gateway.Runtime, *bootstrap.ClientTLSRuntime, error) {
	t.Helper()
	clientServerTLS, err := bootstrap.NewServerTLSRuntimeForTest(gatewayIntegrationTLSBundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		return nil, nil, err
	}
	storerServerTLS, err := bootstrap.NewServerTLSRuntimeForTest(gatewayIntegrationTLSBundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		return nil, nil, err
	}
	storerClientTLS, err := bootstrap.NewClientTLSRuntimeForTest(gatewayIntegrationTLSBundle.ClientConfig(false), 2*time.Second)
	if err != nil {
		return nil, nil, err
	}
	runtime, err := gateway.NewRuntimeForTest(cfg, clientServerTLS, storerServerTLS)
	return runtime, storerClientTLS, err
}

func connectGatewayIntegrationTLS(t testing.TB, conn net.Conn) net.Conn {
	t.Helper()
	clientTLS, err := bootstrap.NewClientTLSRuntimeForTest(gatewayIntegrationTLSBundle.ClientConfig(false), 2*time.Second)
	if err != nil {
		t.Fatalf("create gateway client tls: %v", err)
	}
	secureConn, err := clientTLS.Connect(context.Background(), conn)
	if err != nil {
		t.Fatalf("connect gateway client tls: %v", err)
	}
	return secureConn
}
