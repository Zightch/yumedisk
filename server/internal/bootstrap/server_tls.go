package bootstrap

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"net"
	"time"
)

const DefaultTLSHandshakeTimeout = 5 * time.Second

type ServerTLSRuntime struct {
	config           *tls.Config
	handshakeTimeout time.Duration
}

func LoadServerTLSRuntime(certFile, keyFile string) (*ServerTLSRuntime, error) {
	if certFile == "" || keyFile == "" {
		return nil, errors.New("tls certificate and private key are required")
	}
	certificate, err := tls.LoadX509KeyPair(certFile, keyFile)
	if err != nil {
		return nil, fmt.Errorf("load tls certificate/key: %w", err)
	}
	return &ServerTLSRuntime{
		config: &tls.Config{
			Certificates: []tls.Certificate{certificate},
			MinVersion:   tls.VersionTLS12,
			ClientAuth:   tls.NoClientCert,
		},
		handshakeTimeout: DefaultTLSHandshakeTimeout,
	}, nil
}

func NewServerTLSRuntimeForTest(config *tls.Config, timeout time.Duration) (*ServerTLSRuntime, error) {
	if config == nil || len(config.Certificates) == 0 {
		return nil, errors.New("tls config requires a server certificate")
	}
	if timeout <= 0 {
		return nil, errors.New("tls handshake timeout must be positive")
	}
	cloned := config.Clone()
	cloned.MinVersion = tls.VersionTLS12
	cloned.ClientAuth = tls.NoClientCert
	return &ServerTLSRuntime{config: cloned, handshakeTimeout: timeout}, nil
}

func (r *ServerTLSRuntime) Accept(ctx context.Context, conn net.Conn) (net.Conn, error) {
	if r == nil || r.config == nil {
		return nil, errors.New("tls runtime is required")
	}
	if err := AcceptClientWithCapabilities(conn, map[string]string{"tls": "true"}); err != nil {
		return nil, err
	}

	tlsConn := tls.Server(conn, r.config)
	handshakeCtx, cancel := context.WithTimeout(ctx, r.handshakeTimeout)
	defer cancel()
	if err := tlsConn.HandshakeContext(handshakeCtx); err != nil {
		return nil, fmt.Errorf("tls handshake: %w", err)
	}
	return tlsConn, nil
}
