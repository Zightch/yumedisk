package bootstrap

import (
	"context"
	"errors"
	"io"
	"net"
	"testing"
	"time"
)

func TestHelloExchangeSucceedsWithEmptyBody(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	done := make(chan error, 1)
	go func() {
		done <- AcceptClient(serverConn)
	}()

	response, err := ConnectClient(clientConn)
	if err != nil {
		t.Fatalf("connect client hello: %v", err)
	}
	if response.Version != HelloVersion {
		t.Fatalf("unexpected response version: %d", response.Version)
	}
	if err := <-done; err != nil {
		t.Fatalf("accept client hello: %v", err)
	}
}

func TestAcceptClientRejectsUnsupportedVersion(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	done := make(chan error, 1)
	go func() {
		done <- AcceptClient(serverConn)
	}()

	if err := writeMessage(clientConn, HelloVersion+1, messageTypeRequest, 0, nil); err != nil {
		t.Fatalf("write hello request: %v", err)
	}
	response, err := ReadHelloResponse(clientConn)
	if err != nil {
		t.Fatalf("read hello response: %v", err)
	}
	if response.Status != StatusProtocolVersion {
		t.Fatalf("unexpected hello status: %d", response.Status)
	}
	if err := <-done; !errors.Is(err, ErrProtocolVersion) {
		t.Fatalf("expected protocol version error, got: %v", err)
	}
}

func TestAcceptClientContextTimesOutStalledHello(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()
	defer serverConn.Close()

	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()

	start := time.Now()
	err := AcceptClientContext(ctx, serverConn)
	if err == nil {
		t.Fatal("expected stalled hello to time out")
	}
	var netErr net.Error
	if !errors.As(err, &netErr) || !netErr.Timeout() {
		t.Fatalf("expected timeout connection error, got: %v", err)
	}
	if elapsed := time.Since(start); elapsed > 2*time.Second {
		t.Fatalf("stalled hello took too long to time out: %v", elapsed)
	}
}

func TestAcceptClientContextClearsDeadlineAfterHello(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()
	defer serverConn.Close()

	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()

	done := make(chan error, 1)
	go func() {
		done <- AcceptClientContext(ctx, serverConn)
	}()
	if _, err := ConnectClient(clientConn); err != nil {
		t.Fatalf("connect client hello: %v", err)
	}
	if err := <-done; err != nil {
		t.Fatalf("accept client hello: %v", err)
	}

	// Wait until the shorter context deadline has passed. The bootstrap
	// deadline must already be cleared, otherwise this read would time out.
	<-ctx.Done()
	time.Sleep(20 * time.Millisecond)

	writeDone := make(chan error, 1)
	go func() {
		_, err := clientConn.Write([]byte{0x42})
		writeDone <- err
	}()
	if err := serverConn.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatalf("set read deadline: %v", err)
	}
	buffer := make([]byte, 1)
	if _, err := io.ReadFull(serverConn, buffer); err != nil {
		t.Fatalf("bootstrap deadline leaked into framed transport: %v", err)
	}
	if err := <-writeDone; err != nil {
		t.Fatalf("write after hello: %v", err)
	}
}
