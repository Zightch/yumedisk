package gateway

import (
	"context"
	"fmt"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/transport"
)

const (
	gatewayDialTimeout    = 5 * time.Second
	helloBootstrapTimeout = 5 * time.Second
)

type LinkRuntime struct {
	gatewayAddr      string
	registerClient   *RegisterClient
	sessions         *session.Service
	heartbeatTimeout time.Duration
	dataPlaneConfig  proto.DataPlaneConfig

	activeRuntimeMu sync.RWMutex
	activeRuntime   *transport.Runtime
}

func NewLinkRuntime(
	gatewayAddr string,
	registerInfo RegisterInfo,
	sessions *session.Service,
	heartbeatTimeout time.Duration,
	dataPlaneConfig ...proto.DataPlaneConfig,
) (*LinkRuntime, error) {
	if gatewayAddr == "" {
		return nil, fmt.Errorf("gateway link runtime requires gateway address")
	}
	if sessions == nil {
		return nil, fmt.Errorf("gateway link runtime requires session service")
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
	}, nil
}

func (r *LinkRuntime) Run(ctx context.Context, connectionID uint64, onReady func()) error {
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
	defer conn.Close()

	connStop := make(chan struct{})
	defer close(connStop)
	go func() {
		select {
		case <-ctx.Done():
			_ = conn.Close()
		case <-connStop:
		}
	}()

	if err := runHelloBootstrap(conn); err != nil {
		if ctx.Err() != nil {
			return nil
		}
		return err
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

	runtime := transport.NewRuntime(conn, handler)
	runtime.SetTraceContext("storer gateway link", connectionID)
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
	r.activeRuntimeMu.RLock()
	runtime := r.activeRuntime
	r.activeRuntimeMu.RUnlock()
	if runtime == nil {
		return
	}
	if err := runtime.WritePayload(proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil)); err != nil {
		_ = runtime.Close()
	}
}

func (r *LinkRuntime) NotifySessionClosed(sessionID uint64, body []byte) {
	r.activeRuntimeMu.RLock()
	runtime := r.activeRuntime
	r.activeRuntimeMu.RUnlock()
	if runtime == nil {
		return
	}
	if err := runtime.WriteUrgentControl(proto.BuildNotice(proto.OpSessionCloseNotice, sessionID, body)); err != nil {
		_ = runtime.Close()
	}
}

func (r *LinkRuntime) setActiveRuntime(runtime *transport.Runtime) {
	r.activeRuntimeMu.Lock()
	r.activeRuntime = runtime
	r.activeRuntimeMu.Unlock()
}

func runHelloBootstrap(conn net.Conn) error {
	if err := conn.SetDeadline(time.Now().Add(helloBootstrapTimeout)); err != nil {
		return fmt.Errorf("set hello bootstrap deadline: %w", err)
	}
	defer conn.SetDeadline(time.Time{})

	if _, err := bootstrap.ConnectClient(conn); err != nil {
		return newBootstrapFatalError(fmt.Errorf("hello bootstrap failed: %w", err))
	}
	return nil
}
