package bootstrap

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"math/big"
	"net"
	"testing"
	"time"
)

func TestServerTLSRuntimeUpgradesAfterHello(t *testing.T) {
	certificate, roots := testServerCertificate(t)
	runtime, err := NewServerTLSRuntimeForTest(&tls.Config{
		Certificates: []tls.Certificate{certificate},
	}, time.Second)
	if err != nil {
		t.Fatalf("build tls runtime: %v", err)
	}

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()
	done := make(chan error, 1)
	go func() {
		defer serverConn.Close()
		conn, err := runtime.Accept(context.Background(), serverConn)
		if err == nil {
			_, err = conn.Write([]byte("framed-next"))
		}
		done <- err
	}()

	response, err := ConnectClient(clientConn)
	if err != nil {
		t.Fatalf("hello: %v", err)
	}
	capabilities, err := ParseCapabilities(response.ServerCapabilities)
	if err != nil {
		t.Fatalf("parse capabilities: %v", err)
	}
	if capabilities["tls"] != "true" {
		t.Fatalf("expected tls capability, got %#v", capabilities)
	}

	tlsClient := tls.Client(clientConn, &tls.Config{
		RootCAs:    roots,
		ServerName: "test.staticplant.top",
		MinVersion: tls.VersionTLS12,
	})
	if err := tlsClient.Handshake(); err != nil {
		t.Fatalf("tls handshake: %v", err)
	}
	buffer := make([]byte, len("framed-next"))
	if _, err := tlsClient.Read(buffer); err != nil {
		t.Fatalf("read upgraded stream: %v", err)
	}
	if string(buffer) != "framed-next" {
		t.Fatalf("unexpected upgraded bytes: %q", buffer)
	}
	if err := <-done; err != nil {
		t.Fatalf("server accept: %v", err)
	}
}

func testServerCertificate(t *testing.T) (tls.Certificate, *x509.CertPool) {
	t.Helper()
	privateKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate key: %v", err)
	}
	template := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "test.staticplant.top"},
		DNSNames:     []string{"test.staticplant.top"},
		NotBefore:    time.Now().Add(-time.Minute),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &privateKey.PublicKey, privateKey)
	if err != nil {
		t.Fatalf("create certificate: %v", err)
	}
	parsed, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatalf("parse certificate: %v", err)
	}
	certificate := tls.Certificate{Certificate: [][]byte{der}, PrivateKey: privateKey}
	roots := x509.NewCertPool()
	roots.AddCert(parsed)
	return certificate, roots
}
