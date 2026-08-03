package gateway

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/transport"
)

const (
	gatewayDialTimeout = 5 * time.Second
)

type LinkRuntime struct {
	gatewayAddr      string
	registerClient   *RegisterClient
	sessions         *session.Service
	heartbeatTimeout time.Duration
	dataPlaneConfig  proto.DataPlaneConfig
	tlsEnabled       bool
	tlsRuntime       *bootstrap.ClientTLSRuntime

	activeRuntimeMu sync.RWMutex
	activeRuntime   *transport.Runtime
	noticeGate      *transport.NoticeGate
}

func NewLinkRuntime(
	gatewayAddr string,
	registerInfo RegisterInfo,
	sessions *session.Service,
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
		noticeGate:       transport.NewNoticeGate(),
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

	if r.tlsEnabled {
		secureConn, err := r.tlsRuntime.Connect(ctx, conn)
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return newBootstrapFatalError(err)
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

	runtime := transport.NewRuntimeWithProfile(
		conn,
		handler,
		transport.StorerLinkProfile,
		r.heartbeatTimeout,
	)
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
		if err != nil && !errors.Is(err, net.ErrClosed) {
			runtime.RecordDropDebug()
			log.Printf("drop-debug role=server side=storer-link connection=%d reason=%q watchdog=%+v runtime=%+v", connectionID, err, watchdog.DebugSnapshot(), runtime.DebugSnapshot())
		}
		_ = runtime.Close()
		<-done
		return err
	case err := <-done:
		if err != nil && !errors.Is(err, net.ErrClosed) {
			runtime.RecordDropDebug()
			log.Printf("drop-debug role=server side=storer-link connection=%d reason=%q runtime=%+v", connectionID, err, runtime.DebugSnapshot())
		}
		return err
	}
}

func (r *LinkRuntime) NotifySessionDataChanged(sessionID uint64) {
	var runtime *transport.Runtime
	err := r.noticeGate.SendDataChanged(transport.NoticeKey{SessionID: sessionID}, func() error {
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
	var runtime *transport.Runtime
	dataChanged := proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil)
	err := r.noticeGate.SendClosed(transport.NoticeKey{SessionID: sessionID}, func() error {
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

func (r *LinkRuntime) setActiveRuntime(runtime *transport.Runtime) {
	r.activeRuntimeMu.Lock()
	r.activeRuntime = runtime
	r.activeRuntimeMu.Unlock()
}
