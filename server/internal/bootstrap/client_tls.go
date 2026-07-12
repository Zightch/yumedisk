package bootstrap

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"net"
	"time"
)

type ClientTLSRuntime struct {
	config           *tls.Config
	handshakeTimeout time.Duration
}

func LoadClientTLSRuntime(serverName string, rootCAFiles []string, certFile, keyFile string) (*ClientTLSRuntime, error) {
	if serverName == "" {
		return nil, errors.New("tls server name is required")
	}
	pool, err := x509.SystemCertPool()
	if err != nil {
		return nil, fmt.Errorf("load system CA pool: %w", err)
	}
	if err := appendStrictCAs(pool, rootCAFiles); err != nil {
		return nil, fmt.Errorf("load tls root CA: %w", err)
	}
	config := &tls.Config{
		MinVersion: tls.VersionTLS12,
		ServerName: serverName,
		RootCAs:    pool,
	}
	if certFile != "" || keyFile != "" {
		if certFile == "" || keyFile == "" {
			return nil, errors.New("tls client certificate and private key must be configured together")
		}
		certificate, err := tls.LoadX509KeyPair(certFile, keyFile)
		if err != nil {
			return nil, fmt.Errorf("load tls client certificate/key: %w", err)
		}
		config.Certificates = []tls.Certificate{certificate}
	}
	return &ClientTLSRuntime{config: config, handshakeTimeout: DefaultTLSHandshakeTimeout}, nil
}

func NewClientTLSRuntimeForTest(config *tls.Config, timeout time.Duration) (*ClientTLSRuntime, error) {
	if config == nil || config.RootCAs == nil || config.ServerName == "" {
		return nil, errors.New("tls client config requires RootCAs and ServerName")
	}
	if timeout <= 0 {
		return nil, errors.New("tls handshake timeout must be positive")
	}
	cloned := config.Clone()
	cloned.MinVersion = tls.VersionTLS12
	return &ClientTLSRuntime{config: cloned, handshakeTimeout: timeout}, nil
}

func (r *ClientTLSRuntime) Connect(ctx context.Context, conn net.Conn) (net.Conn, error) {
	if r == nil || r.config == nil {
		return nil, errors.New("tls client runtime is required")
	}
	if err := conn.SetDeadline(time.Now().Add(r.handshakeTimeout)); err != nil {
		return nil, fmt.Errorf("set tls bootstrap deadline: %w", err)
	}
	defer conn.SetDeadline(time.Time{})
	response, err := ConnectClient(conn)
	if err != nil {
		return nil, fmt.Errorf("hello bootstrap failed: %w", err)
	}
	capabilities, err := ParseCapabilities(response.ServerCapabilities)
	if err != nil {
		return nil, fmt.Errorf("parse hello capabilities: %w", err)
	}
	if capabilities["tls"] != "true" {
		return nil, errors.New("gateway does not require tls")
	}

	tlsConn := tls.Client(conn, r.config)
	handshakeCtx, cancel := context.WithTimeout(ctx, r.handshakeTimeout)
	defer cancel()
	if err := tlsConn.HandshakeContext(handshakeCtx); err != nil {
		return nil, fmt.Errorf("tls handshake: %w", err)
	}
	return tlsConn, nil
}
