package bootstrap

import (
	"errors"
	"net"
	"sync"
)

// DefaultMaxAcceptedConnections caps how many connections a single inbound
// listener serves at the same time. Each accepted connection occupies one
// slot until it is closed, so a peer that connects and then stalls in Hello
// cannot pile up unbounded goroutines and file descriptors.
const DefaultMaxAcceptedConnections = 1024

// ErrLimitListenerClosed is returned by LimitListener.Accept after the
// listener has been closed.
var ErrLimitListenerClosed = errors.New("limit listener closed")

// LimitListener returns a listener that serves at most limit connections
// concurrently. When the limit is reached Accept blocks instead of accepting
// more connections, so excess peers wait in the kernel backlog rather than
// consuming process goroutines and file descriptors. A non-positive limit
// disables the cap.
func LimitListener(listener net.Listener, limit int) net.Listener {
	if listener == nil || limit <= 0 {
		return listener
	}
	return &limitListener{
		Listener: listener,
		sem:      make(chan struct{}, limit),
		done:     make(chan struct{}),
	}
}

type limitListener struct {
	net.Listener
	sem       chan struct{}
	done      chan struct{}
	closeOnce sync.Once
}

func (l *limitListener) acquire() bool {
	select {
	case <-l.done:
		return false
	case l.sem <- struct{}{}:
		return true
	}
}

func (l *limitListener) release() {
	<-l.sem
}

func (l *limitListener) Accept() (net.Conn, error) {
	if !l.acquire() {
		return nil, ErrLimitListenerClosed
	}
	conn, err := l.Listener.Accept()
	if err != nil {
		l.release()
		return nil, err
	}
	return &limitListenerConn{
		Conn:    conn,
		release: l.release,
	}, nil
}

func (l *limitListener) Close() error {
	err := l.Listener.Close()
	l.closeOnce.Do(func() {
		close(l.done)
	})
	return err
}

type limitListenerConn struct {
	net.Conn
	releaseOnce sync.Once
	release     func()
}

func (c *limitListenerConn) Close() error {
	err := c.Conn.Close()
	c.releaseOnce.Do(c.release)
	return err
}
