package bootstrap

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/pem"
	"errors"
	"fmt"
	"net"
	"os"
	"strings"
	"time"
)

const DefaultTLSHandshakeTimeout = 5 * time.Second

type ServerTLSRuntime struct {
	config           *tls.Config
	handshakeTimeout time.Duration
}

func LoadServerTLSRuntime(certFile, keyFile string) (*ServerTLSRuntime, error) {
	if certFile == "" && keyFile == "" {
		return nil, nil
	}
	return loadServerTLSRuntime(certFile, keyFile, nil)
}

func LoadMTLSServerTLSRuntime(certFile, keyFile string, clientCAFiles []string) (*ServerTLSRuntime, error) {
	if len(clientCAFiles) == 0 {
		return nil, errors.New("mTLS client CA files are required")
	}
	return loadServerTLSRuntime(certFile, keyFile, clientCAFiles)
}

func loadServerTLSRuntime(certFile, keyFile string, clientCAFiles []string) (*ServerTLSRuntime, error) {
	if certFile == "" || keyFile == "" {
		return nil, errors.New("tls certificate and private key are required")
	}
	certificate, err := tls.LoadX509KeyPair(certFile, keyFile)
	if err != nil {
		return nil, fmt.Errorf("load tls certificate/key: %w", err)
	}
	config := &tls.Config{
		Certificates: []tls.Certificate{certificate},
		MinVersion:   tls.VersionTLS12,
		ClientAuth:   tls.NoClientCert,
	}
	if len(clientCAFiles) > 0 {
		pool := x509.NewCertPool()
		if err := appendStrictCAs(pool, clientCAFiles); err != nil {
			return nil, fmt.Errorf("load tls client CA: %w", err)
		}
		config.ClientAuth = tls.RequireAndVerifyClientCert
		config.ClientCAs = pool
	}
	return &ServerTLSRuntime{
		config:           config,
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
	return &ServerTLSRuntime{config: cloned, handshakeTimeout: timeout}, nil
}

func (r *ServerTLSRuntime) Accept(ctx context.Context, conn net.Conn) (net.Conn, error) {
	if r == nil || r.config == nil {
		return nil, errors.New("tls runtime is required")
	}
	if err := conn.SetDeadline(time.Now().Add(r.handshakeTimeout)); err != nil {
		return nil, fmt.Errorf("set tls bootstrap deadline: %w", err)
	}
	defer conn.SetDeadline(time.Time{})
	tlsConn := tls.Server(conn, r.config)
	handshakeCtx, cancel := context.WithTimeout(ctx, r.handshakeTimeout)
	defer cancel()
	if err := tlsConn.HandshakeContext(handshakeCtx); err != nil {
		return nil, fmt.Errorf("tls handshake: %w", err)
	}
	if err := AcceptClient(tlsConn); err != nil {
		return nil, err
	}
	return tlsConn, nil
}

func appendStrictCAs(pool *x509.CertPool, paths []string) error {
	for _, path := range paths {
		data, err := os.ReadFile(path)
		if err != nil {
			return fmt.Errorf("read %s: %w", path, err)
		}
		remaining := data
		count := 0
		for len(strings.TrimSpace(string(remaining))) > 0 {
			block, rest := pem.Decode(remaining)
			if block == nil {
				return fmt.Errorf("%s contains invalid PEM data", path)
			}
			if block.Type != "CERTIFICATE" || len(block.Headers) != 0 {
				return fmt.Errorf("%s contains unsupported PEM block %q", path, block.Type)
			}
			certificate, err := x509.ParseCertificate(block.Bytes)
			if err != nil {
				return fmt.Errorf("parse certificate in %s: %w", path, err)
			}
			if !certificate.IsCA || !certificate.BasicConstraintsValid || (certificate.KeyUsage != 0 && certificate.KeyUsage&x509.KeyUsageCertSign == 0) {
				return fmt.Errorf("certificate in %s is not a certificate authority", path)
			}
			pool.AddCert(certificate)
			count++
			remaining = rest
		}
		if count == 0 {
			return fmt.Errorf("%s contains no CA certificates", path)
		}
	}
	return nil
}
