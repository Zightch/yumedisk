package storer

import (
	"context"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/testtls"
)

var storerTestTLSBundle = func() *testtls.Bundle {
	bundle, err := testtls.New()
	if err != nil {
		panic(err)
	}
	return bundle
}()

func newRoleRuntimeForTest(t testing.TB, cfg config.StorerConfig) (*RoleRuntime, error) {
	t.Helper()
	if cfg.Role == config.StorerRoleWhole {
		if cfg.Whole.TLSCertFilePath == "" {
			cfg.Whole.TLSCertFilePath = "test-server.crt"
			cfg.Whole.TLSKeyFilePath = "test-server.key"
		}
		serverTLS, err := bootstrap.NewServerTLSRuntimeForTest(storerTestTLSBundle.ServerConfig(false), 2*time.Second)
		if err != nil {
			return nil, err
		}
		return NewRoleRuntimeForTest(cfg, serverTLS, nil)
	}
	clientTLS, err := bootstrap.NewClientTLSRuntimeForTest(storerTestTLSBundle.ClientConfig(false), 2*time.Second)
	if err != nil {
		return nil, err
	}
	cfg.Storer.TLSEnabled = true
	return NewRoleRuntimeForTest(cfg, nil, clientTLS)
}

func acceptTestGatewayTLS(t testing.TB, conn net.Conn) net.Conn {
	t.Helper()
	serverTLS, err := bootstrap.NewServerTLSRuntimeForTest(storerTestTLSBundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		t.Fatalf("create gateway test tls: %v", err)
	}
	secureConn, err := serverTLS.Accept(context.Background(), conn)
	if err != nil {
		t.Fatalf("accept gateway test tls: %v", err)
	}
	return secureConn
}

func connectTestClientTLS(t testing.TB, conn net.Conn) net.Conn {
	t.Helper()
	clientTLS, err := bootstrap.NewClientTLSRuntimeForTest(storerTestTLSBundle.ClientConfig(false), 2*time.Second)
	if err != nil {
		t.Fatalf("create client test tls: %v", err)
	}
	secureConn, err := clientTLS.Connect(context.Background(), conn)
	if err != nil {
		t.Fatalf("connect client test tls: %v", err)
	}
	return secureConn
}
