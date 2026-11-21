// Package heartbeat provides the connection watchdog shared by the gateway
// client and storer link runtimes.
package heartbeat

import (
	"net"
	"sync"
	"sync/atomic"
	"time"
)

// Watchdog closes a connection when the peer stops sending heartbeats.
type Watchdog struct {
	timeout    time.Duration
	timeoutErr error

	deadlineUnixNano atomic.Int64
	stop             chan struct{}
	stopOnce         sync.Once
}

func New(timeout time.Duration, timeoutErr error) *Watchdog {
	return &Watchdog{
		timeout:    timeout,
		timeoutErr: timeoutErr,
		stop:       make(chan struct{}),
	}
}

func (w *Watchdog) Mark() {
	w.deadlineUnixNano.Store(time.Now().Add(w.timeout).UnixNano())
}

func (w *Watchdog) Marked() bool {
	return w.deadlineUnixNano.Load() != 0
}

func (w *Watchdog) Start(conn net.Conn) <-chan error {
	errCh := make(chan error, 1)
	interval := w.timeout / 3
	if interval < 10*time.Millisecond {
		interval = 10 * time.Millisecond
	}

	go func() {
		ticker := time.NewTicker(interval)
		defer ticker.Stop()

		for {
			select {
			case <-ticker.C:
				deadline := w.deadlineUnixNano.Load()
				if deadline == 0 {
					continue
				}
				if time.Now().UnixNano() < deadline {
					continue
				}
				_ = conn.Close()
				errCh <- w.timeoutErr
				return
			case <-w.stop:
				return
			}
		}
	}()

	return errCh
}

func (w *Watchdog) Stop() {
	w.stopOnce.Do(func() {
		close(w.stop)
	})
}
