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
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	storerruntime "yumedisk/server/internal/gateway/storer"
	"yumedisk/server/internal/sessionio"
)

type Runtime struct {
	cfg           config.GatewayConfig
	clientHandler *gatewayclient.Handler
	storerRoutes  *storerruntime.Registry
	nextConn      atomic.Uint64

	notices   *gatewayclient.NoticeRuntime
	clientTLS *bootstrap.ServerTLSRuntime
	storerTLS *bootstrap.ServerTLSRuntime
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
		clientTLS:     clientTLS,
		storerTLS:     storerTLS,
		notices:       gatewayclient.NewNoticeRuntime("gateway client"),
	}
	clientHandler.SetRuntimeIndex(runtime.notices)
	clientHandler.SetSessionCloseNotifier(runtime.notices)
	clientHandler.SetSessionDataChangedNotifier(runtime.notices)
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
	hooks := gatewayclient.NewClientConnectionHooks(
		"gateway client",
		r.clientTLS,
		func(runtime *sessionio.Runtime, state *connectionpkg.State) {
			r.clientHandler.BindRuntime(state.ID, runtime)
		},
		func(state *connectionpkg.State) {
			r.clientHandler.UnbindRuntime(state.ID)
			r.notices.ResetConnection(state.ID)
		},
	)
	connectionpkg.ServeAcceptedConnection(ctx, conn, r.clientHandler, connectionID, hooks)
}
