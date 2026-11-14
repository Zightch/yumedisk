package gateway

import (
	"context"
	"errors"
	"fmt"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	gatewayclient "yumedisk/server/internal/gateway/client"
	storerruntime "yumedisk/server/internal/gateway/storer"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio"
)

type Runtime struct {
	cfg           config.GatewayConfig
	clientHandler *gatewayclient.Handler
	storerRoutes  *storerruntime.Registry
	nextConn      atomic.Uint64

	clientConnMu sync.RWMutex
	clientConns  map[uint64]*clientConnection
	clientTLS    *bootstrap.ServerTLSRuntime
	storerTLS    *bootstrap.ServerTLSRuntime
	noticeGate   *sessionio.NoticeGate
}

type clientConnection struct {
	runtime *sessionio.Runtime
}

const (
	storerHeartbeatInterval = 5 * time.Second
	storerHeartbeatTimeout  = 5 * time.Second
)

func NewRuntime(cfg config.GatewayConfig) (*Runtime, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	clientTLS, err := bootstrap.LoadServerTLSRuntime(
		cfg.ResolveTLSPath(cfg.Client.TLSCertFilePath),
		cfg.ResolveTLSPath(cfg.Client.TLSKeyFilePath),
	)
	if err != nil {
		return nil, fmt.Errorf("load client tls runtime: %w", err)
	}
	var storerTLS *bootstrap.ServerTLSRuntime
	caPaths := resolveTLSPaths(cfg, cfg.Storer.TLSCAFilePaths)
	if len(caPaths) == 0 {
		storerTLS, err = bootstrap.LoadServerTLSRuntime(
			cfg.ResolveTLSPath(cfg.Storer.TLSCertFilePath),
			cfg.ResolveTLSPath(cfg.Storer.TLSKeyFilePath),
		)
	} else {
		storerTLS, err = bootstrap.LoadMTLSServerTLSRuntime(
			cfg.ResolveTLSPath(cfg.Storer.TLSCertFilePath),
			cfg.ResolveTLSPath(cfg.Storer.TLSKeyFilePath),
			caPaths,
		)
	}
	if err != nil {
		return nil, fmt.Errorf("load storer tls runtime: %w", err)
	}
	return newRuntime(cfg, clientTLS, storerTLS)
}

func NewRuntimeForTest(cfg config.GatewayConfig, clientTLS, storerTLS *bootstrap.ServerTLSRuntime) (*Runtime, error) {
	if clientTLS == nil || storerTLS == nil {
		return nil, errors.New("gateway test runtime requires client and storer tls runtimes")
	}
	return newRuntime(cfg, clientTLS, storerTLS)
}

func newRuntime(cfg config.GatewayConfig, clientTLS, storerTLS *bootstrap.ServerTLSRuntime) (*Runtime, error) {
	storerRoutes := storerruntime.NewRegistry()
	clientHandler, err := gatewayclient.NewHandler(storerRoutes, storerRoutes.DataPlane())
	if err != nil {
		return nil, err
	}
	runtime := &Runtime{
		cfg:           cfg,
		clientHandler: clientHandler,
		storerRoutes:  storerRoutes,
		clientConns:   make(map[uint64]*clientConnection),
		clientTLS:     clientTLS,
		storerTLS:     storerTLS,
		noticeGate:    sessionio.NewNoticeGate(),
	}
	clientHandler.SetSessionCloseNotifier(runtime)
	clientHandler.SetSessionDataChangedNotifier(runtime)
	storerRoutes.SetDisconnectHandler(clientHandler)
	storerRoutes.SetCloseHandler(clientHandler)
	storerRoutes.SetDataChangedHandler(clientHandler)
	return runtime, nil
}

func (r *Runtime) Run(ctx context.Context) error {
	clientListener, err := net.Listen("tcp", r.cfg.Client.ListenAddr)
	if err != nil {
		return fmt.Errorf("listen client on %s: %w", r.cfg.Client.ListenAddr, err)
	}
	defer clientListener.Close()

	storerListener, err := net.Listen("tcp", r.cfg.Storer.ListenAddr)
	if err != nil {
		return fmt.Errorf("listen storer on %s: %w", r.cfg.Storer.ListenAddr, err)
	}
	defer storerListener.Close()

	go func() {
		<-ctx.Done()
		_ = clientListener.Close()
		_ = storerListener.Close()
	}()

	errCh := make(chan error, 2)
	var once sync.Once
	report := func(err error) {
		if err == nil {
			return
		}
		once.Do(func() {
			errCh <- err
		})
	}

	go func() {
		report(gatewayclient.ServeClientListener(
			ctx,
			clientListener,
			"client",
			func() uint64 { return r.nextConn.Add(1) },
			r.serveClientConnection,
		))
	}()
	go func() {
		report(storerruntime.ServeListener(
			ctx,
			storerListener,
			func() uint64 { return r.nextConn.Add(1) },
			r.storerRoutes,
			r.cfg.Storer.GatewayToken,
			storerHeartbeatInterval,
			storerHeartbeatTimeout,
			r.storerTLS,
		))
	}()

	select {
	case <-ctx.Done():
		return nil
	case err := <-errCh:
		return err
	}
}

func resolveTLSPaths(cfg config.GatewayConfig, paths []string) []string {
	resolved := make([]string, len(paths))
	for index, path := range paths {
		resolved[index] = cfg.ResolveTLSPath(path)
	}
	return resolved
}

func (r *Runtime) ClientListenAddr() string {
	return r.cfg.Client.ListenAddr
}

func (r *Runtime) StorerListenAddr() string {
	return r.cfg.Storer.ListenAddr
}

func (r *Runtime) serveClientConnection(ctx context.Context, connectionID uint64, conn net.Conn) {
	gatewayclient.ServeAcceptedClientConnection(ctx, conn, r.clientHandler, connectionID, gatewayclient.ClientConnectionHooks{
		LogPrefix:  "gateway client",
		TLSRuntime: r.clientTLS,
		OnRuntimeReady: func(runtime *sessionio.Runtime, state *gatewayclient.ConnectionState) {
			r.clientConnMu.Lock()
			r.clientConns[state.ID] = &clientConnection{
				runtime: runtime,
			}
			r.clientConnMu.Unlock()
			r.clientHandler.BindRuntime(state.ID, runtime)
		},
		OnClosed: func(state *gatewayclient.ConnectionState) {
			r.clientHandler.UnbindRuntime(state.ID)
			r.clientConnMu.Lock()
			delete(r.clientConns, state.ID)
			r.clientConnMu.Unlock()
			r.noticeGate.ResetConnection(state.ID)
		},
	})
}

func (r *Runtime) NotifySessionClosed(sessionID uint64, clientConnectionID uint64, body []byte) {
	var client *clientConnection
	dataChanged := proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil)
	err := r.noticeGate.SendClosed(sessionio.NoticeKey{
		ConnectionID: clientConnectionID,
		SessionID:    sessionID,
	}, func() error {
		r.clientConnMu.RLock()
		client = r.clientConns[clientConnectionID]
		r.clientConnMu.RUnlock()
		if client == nil {
			return nil
		}
		client.runtime.DropQueuedNormalPayload(dataChanged)
		return client.runtime.TryWriteUrgentControl(proto.BuildNotice(
			proto.OpSessionCloseNotice,
			sessionID,
			body,
		))
	})
	if err != nil {
		if client != nil {
			_ = client.runtime.Close()
		}
	}
}

func (r *Runtime) NotifySessionDataChanged(sessionID uint64, clientConnectionID uint64) {
	var client *clientConnection
	err := r.noticeGate.SendDataChanged(sessionio.NoticeKey{
		ConnectionID: clientConnectionID,
		SessionID:    sessionID,
	}, func() error {
		r.clientConnMu.RLock()
		client = r.clientConns[clientConnectionID]
		r.clientConnMu.RUnlock()
		if client == nil {
			return nil
		}
		return client.runtime.TryWritePayload(proto.BuildNotice(
			proto.OpSessionDataChangedNotice,
			sessionID,
			nil,
		))
	})
	if err != nil {
		if client != nil {
			_ = client.runtime.Close()
		}
	}
}
