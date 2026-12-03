package bootstrap

import (
	"errors"
	"net"
	"sync"
	"testing"
	"time"
)

func TestLimitListenerBlocksAtLimitUntilConnectionCloses(t *testing.T) {
	t.Parallel()

	raw := &channelListener{conns: make(chan net.Conn, 2), closed: make(chan struct{})}
	limited := LimitListener(raw, 1)
	defer limited.Close()

	serverConnOne, clientConnOne := net.Pipe()
	defer clientConnOne.Close()
	raw.conns <- serverConnOne

	first, err := limited.Accept()
	if err != nil {
		t.Fatalf("accept first connection: %v", err)
	}

	serverConnTwo, clientConnTwo := net.Pipe()
	defer clientConnTwo.Close()
	raw.conns <- serverConnTwo

	accepted := make(chan net.Conn, 1)
	acceptDone := make(chan error, 1)
	go func() {
		conn, err := limited.Accept()
		if err != nil {
			acceptDone <- err
			return
		}
		accepted <- conn
	}()

	select {
	case conn := <-accepted:
		_ = conn.Close()
		t.Fatal("accepted a connection beyond the limit")
	case err := <-acceptDone:
		t.Fatalf("accept failed while at the limit: %v", err)
	case <-time.After(100 * time.Millisecond):
	}

	if err := first.Close(); err != nil {
		t.Fatalf("close first connection: %v", err)
	}

	select {
	case conn := <-accepted:
		_ = conn.Close()
	case err := <-acceptDone:
		t.Fatalf("accept failed after a slot was released: %v", err)
	case <-time.After(time.Second):
		t.Fatal("accept did not resume after a slot was released")
	}
}

func TestLimitListenerCloseUnblocksAccept(t *testing.T) {
	t.Parallel()

	raw := &channelListener{conns: make(chan net.Conn, 1), closed: make(chan struct{})}
	limited := LimitListener(raw, 1)

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()
	defer serverConn.Close()
	raw.conns <- serverConn

	first, err := limited.Accept()
	if err != nil {
		t.Fatalf("accept first connection: %v", err)
	}
	defer first.Close()

	acceptDone := make(chan error, 1)
	go func() {
		_, err := limited.Accept()
		acceptDone <- err
	}()

	time.Sleep(20 * time.Millisecond)
	if err := limited.Close(); err != nil {
		t.Fatalf("close limited listener: %v", err)
	}

	select {
	case err := <-acceptDone:
		if !errors.Is(err, ErrLimitListenerClosed) {
			t.Fatalf("expected ErrLimitListenerClosed, got: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("accept did not unblock after the listener was closed")
	}
}

type channelListener struct {
	conns  chan net.Conn
	closed chan struct{}
	once   sync.Once
}

func (l *channelListener) Accept() (net.Conn, error) {
	select {
	case conn := <-l.conns:
		return conn, nil
	case <-l.closed:
		return nil, net.ErrClosed
	}
}

func (l *channelListener) Close() error {
	l.once.Do(func() {
		close(l.closed)
	})
	return nil
}

func (l *channelListener) Addr() net.Addr {
	return &net.TCPAddr{}
}
