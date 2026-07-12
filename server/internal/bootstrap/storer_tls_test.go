package bootstrap

import (
	"context"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/testtls"
)

func TestStorerTLSBootstrapOneWay(t *testing.T) {
	t.Parallel()
	bundle, err := testtls.New()
	if err != nil {
		t.Fatal(err)
	}
	server, err := NewServerTLSRuntimeForTest(bundle.ServerConfig(false), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	client, err := NewClientTLSRuntimeForTest(bundle.ClientConfig(false), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	serverResult := make(chan error, 1)
	go func() {
		_, err := server.Accept(context.Background(), serverConn)
		serverResult <- err
	}()
	if _, err := client.Connect(context.Background(), clientConn); err != nil {
		t.Fatalf("client connect: %v", err)
	}
	if err := <-serverResult; err != nil {
		t.Fatalf("server accept: %v", err)
	}
}

func TestStorerTLSBootstrapMutualAuthentication(t *testing.T) {
	t.Parallel()
	bundle, err := testtls.New()
	if err != nil {
		t.Fatal(err)
	}
	server, err := NewServerTLSRuntimeForTest(bundle.ServerConfig(true), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	client, err := NewClientTLSRuntimeForTest(bundle.ClientConfig(true), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	serverResult := make(chan error, 1)
	go func() {
		_, err := server.Accept(context.Background(), serverConn)
		serverResult <- err
	}()
	if _, err := client.Connect(context.Background(), clientConn); err != nil {
		t.Fatalf("client connect: %v", err)
	}
	if err := <-serverResult; err != nil {
		t.Fatalf("server accept: %v", err)
	}
}

func TestStorerTLSBootstrapRejectsMissingClientCertificate(t *testing.T) {
	t.Parallel()
	bundle, err := testtls.New()
	if err != nil {
		t.Fatal(err)
	}
	server, err := NewServerTLSRuntimeForTest(bundle.ServerConfig(true), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	client, err := NewClientTLSRuntimeForTest(bundle.ClientConfig(false), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	serverResult := make(chan error, 1)
	go func() {
		_, err := server.Accept(context.Background(), serverConn)
		serverResult <- err
	}()
	clientResult := make(chan error, 1)
	go func() {
		_, err := client.Connect(context.Background(), clientConn)
		clientResult <- err
	}()
	serverErr := <-serverResult
	clientErr := <-clientResult
	if serverErr == nil && clientErr == nil {
		t.Fatal("expected mTLS handshake without client certificate to fail")
	}
}
