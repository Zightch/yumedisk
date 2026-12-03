package link

import (
	"context"
	"fmt"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
	storersession "yumedisk/server/internal/storer/session"
)

const (
	gatewayDialTimeout = 5 * time.Second
)

// connectionCloser owns the gateway connection handle shared between Run and
// the context-cancellation goroutine. TLS replaces the raw TCP handle, so the
// current handle lives in one place behind a mutex and is closed at most once,
// whichever caller gets there first.
type connectionCloser struct {
	mu     sync.Mutex
	conn   net.Conn
	closed bool
}

func newConnectionCloser(conn net.Conn) *connectionCloser {
	return &connectionCloser{conn: conn}
}

// replace points the closer at the wrapped connection. It reports false when
// cancellation already closed the connection while the TLS handshake was in
// flight; the wrapper then shares an already closed TCP handle and needs no
// separate close.
func (c *connectionCloser) replace(conn net.Conn) bool {
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return false
	}
	c.conn = conn
	c.mu.Unlock()
	return true
}

func (c *connectionCloser) close() {
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return
	}
	c.closed = true
	conn := c.conn
	c.conn = nil
	c.mu.Unlock()
	if conn != nil {
		_ = conn.Close()
	}
}

type LinkRuntime struct {
	gatewayAddr      string
	registerClient   *RegisterClient
	sessions         *storersession.Service
	heartbeatTimeout time.Duration
	dataPlaneConfig  proto.DataPlaneConfig
	tlsEnabled       bool
	tlsRuntime       *bootstrap.ClientTLSRuntime

	activeRuntimeMu sync.RWMutex
	activeRuntime   *sessionio.Runtime
	noticeGate      *writer.NoticeGate
}

func NewLinkRuntime(
	gatewayAddr string,
	registerInfo RegisterInfo,
	sessions *storersession.Service,
	heartbeatTimeout time.Duration,
	tlsEnabled bool,
	tlsRuntime *bootstrap.ClientTLSRuntime,
	dataPlaneConfig ...proto.DataPlaneConfig,
) (*LinkRuntime, error) {
	if gatewayAddr == "" {
		return nil, fmt.Errorf("gateway link runtime requires gateway address")
	}
	if sessions == nil {
		return nil, fmt.Errorf("gateway link runtime requires session service")
	}
	if tlsEnabled && tlsRuntime == nil {
		return nil, fmt.Errorf("gateway link runtime requires tls runtime")
	}
	config := proto.DefaultDataPlaneConfig()
	if len(dataPlaneConfig) > 0 {
		config = dataPlaneConfig[0]
	}

	return &LinkRuntime{
		gatewayAddr:      gatewayAddr,
		registerClient:   NewRegisterClient(registerInfo),
		sessions:         sessions,
		heartbeatTimeout: heartbeatTimeout,
		dataPlaneConfig:  config,
		tlsEnabled:       tlsEnabled,
		tlsRuntime:       tlsRuntime,
		noticeGate:       writer.NewNoticeGate(),
	}, nil
}

func (r *LinkRuntime) Run(ctx context.Context, connectionID uint64, onReady func()) error {
	r.noticeGate.Reset()
	defer r.noticeGate.Reset()

	dialCtx, dialCancel := context.WithTimeout(ctx, gatewayDialTimeout)
	defer dialCancel()

	dialer := net.Dialer{Timeout: gatewayDialTimeout}
	conn, err := dialer.DialContext(dialCtx, "tcp", r.gatewayAddr)
	if err != nil {
		if ctx.Err() != nil {
			return nil
		}
		return fmt.Errorf("dial gateway %s: %w", r.gatewayAddr, err)
	}
	defer r.sessions.CloseConnection(connectionID)

	// The cancellation goroutine only ever sees this holder, never the conn
	// variable that is reassigned to the TLS wrapper below.
	closer := newConnectionCloser(conn)
	defer closer.close()

	connStop := make(chan struct{})
	defer close(connStop)
	go func() {
		select {
		case <-ctx.Done():
			closer.close()
		case <-connStop:
		}
	}()

	if r.tlsEnabled {
		secureConn, err := r.tlsRuntime.Connect(ctx, conn)
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return newBootstrapFatalError(err)
		}
		if !closer.replace(secureConn) {
			// Cancellation closed the raw TCP handle while the handshake was
			// completing; the wrapper needs no separate close of its own.
			return nil
		}
		conn = secureConn
	} else if _, err := bootstrap.ConnectClient(conn); err != nil {
		if ctx.Err() != nil {
			return nil
		}
		return newBootstrapFatalError(fmt.Errorf("hello bootstrap failed: %w", err))
	}
	if err := r.registerClient.Register(conn); err != nil {
		if ctx.Err() != nil {
			return nil
		}
		return err
	}
	if onReady != nil {
		onReady()
	}

	watchdog := newLinkHeartbeatWatchdog(r.heartbeatTimeout)
	handler := newDataPlaneHandler(connectionID, r.sessions, watchdog, r.dataPlaneConfig)
	watchdog.Mark()
	watchdogErr := watchdog.Start(conn)
	defer watchdog.Stop()

	runtime := sessionio.NewRuntimeWithProfile(
		conn,
		handler,
		frameclass.StorerLinkProfile,
		r.heartbeatTimeout,
	)
	handler.setRuntime(runtime)
	runtime.SetVersionLookup(func(sessionID uint64) uint16 {
		version, err := r.sessions.CompactVersion(sessionID)
		if err != nil {
			return 0
		}
		return version
	})
	// The storer's session ownership lives in the session service: Open stamps
	// the link connection id on every record, and connections never reuse ids
	// across reconnects. Without this lookup a close notice for an id opened on
	// another link would allocate a close barrier entry in this connection's
	// runtime before the handler discards it.
	runtime.SetSessionOwnershipLookup(func(sessionID uint64) bool {
		return r.ownsSession(connectionID, sessionID)
	})
	r.setActiveRuntime(runtime)
	defer r.setActiveRuntime(nil)
	done := make(chan error, 1)
	go func() {
		done <- runtime.Run()
	}()

	select {
	case <-ctx.Done():
		_ = runtime.Close()
		<-done
		return nil
	case err := <-watchdogErr:
		_ = runtime.Close()
		<-done
		return err
	case err := <-done:
		return err
	}
}

func (r *LinkRuntime) NotifySessionDataChanged(sessionID uint64) {
	var runtime *sessionio.Runtime
	err := r.noticeGate.SendDataChanged(writer.NoticeKey{SessionID: sessionID}, func() error {
		r.activeRuntimeMu.RLock()
		runtime = r.activeRuntime
		r.activeRuntimeMu.RUnlock()
		if runtime == nil {
			return nil
		}
		return runtime.TryWritePayload(proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil))
	})
	if err != nil && runtime != nil {
		_ = runtime.Close()
	}
}

func (r *LinkRuntime) NotifySessionClosed(sessionID uint64, body []byte) {
	var runtime *sessionio.Runtime
	dataChanged := proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil)
	err := r.noticeGate.SendClosed(writer.NoticeKey{SessionID: sessionID}, func() error {
		r.activeRuntimeMu.RLock()
		runtime = r.activeRuntime
		r.activeRuntimeMu.RUnlock()
		if runtime == nil {
			return nil
		}
		runtime.DropQueuedNormalPayload(dataChanged)
		return runtime.TryWriteUrgentControl(proto.BuildNotice(proto.OpSessionCloseNotice, sessionID, body))
	})
	if err != nil && runtime != nil {
		_ = runtime.Close()
	}
}

func (r *LinkRuntime) setActiveRuntime(runtime *sessionio.Runtime) {
	r.activeRuntimeMu.Lock()
	r.activeRuntime = runtime
	r.activeRuntimeMu.Unlock()
}

// ownsSession reports whether sessionID was opened on link connectionID. The
// session service records the opening connection on every session, so it is
// the storer-side ownership source; closing records stay owned while their
// I/O drains, which keeps a duplicate close notice behind the same barrier.
func (r *LinkRuntime) ownsSession(connectionID uint64, sessionID uint64) bool {
	record, ok := r.sessions.Manager().Get(sessionID)
	return ok && record.Connection == connectionID
}
