package storer

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/proto"
	storegatewaylink "yumedisk/server/internal/storer/gateway/link"
)

type Runtime interface {
	Run(ctx context.Context) error
}

const storerLinkHeartbeatTimeout = 10 * time.Second
const storerLinkReconnectInterval = 5 * time.Second

var ErrStorerBootstrapFatal = errors.New("storer bootstrap fatal")

type StorerRuntime struct {
	links    []*storerLinkWorker
	nextConn atomic.Uint64
}

func NewStorerRuntime(cfg config.StorerConfig, core *Core, tlsRuntime *bootstrap.ClientTLSRuntime) (*StorerRuntime, error) {
	if cfg.Role != config.StorerRoleStorer {
		return nil, fmt.Errorf("storer runtime requires role=%q", config.StorerRoleStorer)
	}
	if core == nil {
		return nil, fmt.Errorf("storer runtime requires non-nil core")
	}
	if tlsRuntime == nil {
		return nil, fmt.Errorf("storer runtime requires tls runtime")
	}

	rwExport, ok := core.Export(ExportIDRW)
	if !ok {
		return nil, fmt.Errorf("storer runtime requires rw export")
	}
	dataPlaneConfig := storegatewaylinkProtoConfig(cfg)

	rwLinkRuntime, err := storegatewaylink.NewLinkRuntime(
		cfg.Storer.GatewayAddr,
		rwExport.GatewayRegisterInfo(cfg.Storer.GatewayToken),
		rwExport.SessionService(),
		storerLinkHeartbeatTimeout,
		tlsRuntime,
		dataPlaneConfig,
	)
	if err != nil {
		return nil, err
	}

	links := []*storerLinkWorker{
		newStorerLinkWorker("rw", rwLinkRuntime),
	}

	if roExport, ok := core.Export(ExportIDRO); ok {
		roLinkRuntime, err := storegatewaylink.NewLinkRuntime(
			cfg.Storer.GatewayAddr,
			roExport.GatewayRegisterInfo(cfg.Storer.GatewayToken),
			roExport.SessionService(),
			storerLinkHeartbeatTimeout,
			tlsRuntime,
			dataPlaneConfig,
		)
		if err != nil {
			return nil, err
		}
		links = append(links, newStorerLinkWorker("ro", roLinkRuntime))
		core.SetDataChangedNotifier(roLinkRuntime)
	}

	return &StorerRuntime{
		links: links,
	}, nil
}

func (r *StorerRuntime) Run(ctx context.Context) error {
	var wg sync.WaitGroup
	errCh := make(chan error, len(r.links))
	for _, link := range r.links {
		wg.Add(1)
		go func(link *storerLinkWorker) {
			defer wg.Done()
			if err := link.Run(ctx, &r.nextConn); err != nil {
				errCh <- err
			}
		}(link)
	}

	done := make(chan struct{})
	go func() {
		wg.Wait()
		close(done)
	}()

	select {
	case <-ctx.Done():
		<-done
		return nil
	case err := <-errCh:
		return err
	}
}

type RoleRuntime struct {
	cfg     config.StorerConfig
	core    *Core
	runtime Runtime
}

func NewRoleRuntime(cfg config.StorerConfig) (*RoleRuntime, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	var serverTLS *bootstrap.ServerTLSRuntime
	var clientTLS *bootstrap.ClientTLSRuntime
	var err error
	if cfg.Role == config.StorerRoleWhole {
		serverTLS, err = bootstrap.LoadServerTLSRuntime(
			cfg.ResolveTLSPath(cfg.Whole.TLSCertFilePath),
			cfg.ResolveTLSPath(cfg.Whole.TLSKeyFilePath),
		)
	} else {
		serverName, splitErr := gatewayServerName(cfg.Storer.GatewayAddr)
		if splitErr != nil {
			return nil, splitErr
		}
		clientTLS, err = bootstrap.LoadClientTLSRuntime(
			serverName,
			resolveStorerTLSPaths(cfg, cfg.Storer.TLSCAFilePaths),
			cfg.ResolveTLSPath(cfg.Storer.TLSCertFilePath),
			cfg.ResolveTLSPath(cfg.Storer.TLSKeyFilePath),
		)
	}
	if err != nil {
		return nil, fmt.Errorf("load tls runtime: %w", err)
	}
	return newRoleRuntime(cfg, serverTLS, clientTLS)
}

func NewRoleRuntimeForTest(cfg config.StorerConfig, serverTLS *bootstrap.ServerTLSRuntime, clientTLS *bootstrap.ClientTLSRuntime) (*RoleRuntime, error) {
	return newRoleRuntime(cfg, serverTLS, clientTLS)
}

func newRoleRuntime(cfg config.StorerConfig, serverTLS *bootstrap.ServerTLSRuntime, clientTLS *bootstrap.ClientTLSRuntime) (*RoleRuntime, error) {
	core, err := NewCore(cfg)
	if err != nil {
		return nil, err
	}

	runtime, err := newRuntimeForRole(cfg, core, serverTLS, clientTLS)
	if err != nil {
		_ = core.Close()
		return nil, err
	}

	return &RoleRuntime{
		cfg:     cfg,
		core:    core,
		runtime: runtime,
	}, nil
}

func (r *RoleRuntime) Close() error {
	if r == nil || r.core == nil {
		return nil
	}
	return r.core.Close()
}

func (r *RoleRuntime) Run(ctx context.Context) error {
	return r.runtime.Run(ctx)
}

func (r *RoleRuntime) Role() config.StorerRole {
	return r.cfg.Role
}

func (r *RoleRuntime) StoragePath() string {
	return r.core.StoragePath()
}

func (r *RoleRuntime) ListenAddr() string {
	if runtime, ok := r.runtime.(*WholeRuntime); ok {
		return runtime.ListenAddr()
	}
	return ""
}

func (r *RoleRuntime) GatewayAddr() string {
	if r.cfg.Role != config.StorerRoleStorer {
		return ""
	}
	return r.cfg.Storer.GatewayAddr
}

func newRuntimeForRole(cfg config.StorerConfig, core *Core, serverTLS *bootstrap.ServerTLSRuntime, clientTLS *bootstrap.ClientTLSRuntime) (Runtime, error) {
	switch cfg.Role {
	case config.StorerRoleWhole:
		return NewWholeRuntime(cfg, core, serverTLS)
	case config.StorerRoleStorer:
		return NewStorerRuntime(cfg, core, clientTLS)
	default:
		return nil, fmt.Errorf("unsupported role: %q", cfg.Role)
	}
}

func gatewayServerName(address string) (string, error) {
	host, _, err := net.SplitHostPort(address)
	if err != nil {
		return "", fmt.Errorf("invalid storer.gateway_addr %q: %w", address, err)
	}
	if host == "" {
		return "", errors.New("storer.gateway_addr host must not be empty")
	}
	return host, nil
}

func resolveStorerTLSPaths(cfg config.StorerConfig, paths []string) []string {
	resolved := make([]string, len(paths))
	for index, path := range paths {
		resolved[index] = cfg.ResolveTLSPath(path)
	}
	return resolved
}

func storegatewaylinkProtoConfig(cfg config.StorerConfig) proto.DataPlaneConfig {
	return proto.DataPlaneConfig{
		CompressionEnabled: cfg.Network.CompressionEnabled(),
	}
}

type storerLinkWorker struct {
	label           string
	linkRuntime     *storegatewaylink.LinkRuntime
	retryInterval   time.Duration
	logf            func(format string, args ...any)
	reconnectingLog bool
}

func newStorerLinkWorker(label string, linkRuntime *storegatewaylink.LinkRuntime) *storerLinkWorker {
	return &storerLinkWorker{
		label:         label,
		linkRuntime:   linkRuntime,
		retryInterval: storerLinkReconnectInterval,
		logf:          log.Printf,
	}
}

func (w *storerLinkWorker) Run(ctx context.Context, nextConn *atomic.Uint64) error {
	if w == nil || w.linkRuntime == nil {
		return nil
	}

	for {
		if ctx.Err() != nil {
			return nil
		}

		connectionID := nextConn.Add(1)
		err := w.linkRuntime.Run(ctx, connectionID, func() {
			if w.reconnectingLog {
				w.logf("%s重连成功", w.label)
				w.reconnectingLog = false
			}
		})
		if err != nil && storegatewaylink.IsBootstrapFatal(err) {
			return fmt.Errorf("%w: %s bootstrap failed: %v", ErrStorerBootstrapFatal, w.label, err)
		}
		if ctx.Err() != nil {
			return nil
		}

		if !w.reconnectingLog {
			w.logf("%s重连中...", w.label)
			w.reconnectingLog = true
		}

		timer := time.NewTimer(w.retryInterval)
		select {
		case <-ctx.Done():
			if !timer.Stop() {
				<-timer.C
			}
			return nil
		case <-timer.C:
		}
	}
}
