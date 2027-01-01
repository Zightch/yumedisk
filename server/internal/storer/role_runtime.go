package storer

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/storer/gateway/link"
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
	runtime := &StorerRuntime{}
	for _, id := range core.ExportIDs() {
		export, ok := core.Export(id)
		if !ok {
			return nil, fmt.Errorf("storer runtime requires %s export", id)
		}
		remote, err := link.NewLinkRuntime(
			cfg.Storer.GatewayAddr, export.GatewayRegisterInfo(cfg.Storer.GatewayToken),
			export.SessionService(), storerLinkHeartbeatTimeout, cfg.Storer.TLSEnabled, tlsRuntime, linkProtoConfig(cfg),
		)
		if err != nil {
			return nil, err
		}
		runtime.links = append(runtime.links, newStorerLinkWorker(string(id), remote))
		if export.ReadOnly() {
			core.SetDataChangedNotifier(remote)
		}
	}
	return runtime, nil
}

// A fatal bootstrap error ends the entire role, not just one export.
// Join the other link before the caller can close the shared backend.
func (r *StorerRuntime) Run(ctx context.Context) error {
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	results := make(chan error, len(r.links))
	for _, worker := range r.links {
		go func() { results <- worker.Run(ctx, &r.nextConn) }()
	}
	var first error
	for range r.links {
		if err := <-results; err != nil && first == nil {
			first = err
			cancel()
		}
	}
	return first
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
	prepared, err := backend.Prepare(cfg)
	if err != nil {
		return nil, err
	}
	var serverTLS *bootstrap.ServerTLSRuntime
	var clientTLS *bootstrap.ClientTLSRuntime
	loadTLS := func() error {
		if cfg.Role == config.StorerRoleWhole {
			var err error
			serverTLS, err = bootstrap.LoadServerTLSRuntime(
				cfg.ResolveTLSPath(cfg.Whole.TLSCertFilePath),
				cfg.ResolveTLSPath(cfg.Whole.TLSKeyFilePath),
			)
			return err
		}
		if cfg.Storer.TLSEnabled {
			serverName, splitErr := gatewayServerName(cfg.Storer.GatewayAddr)
			if splitErr != nil {
				return splitErr
			}
			var err error
			clientTLS, err = bootstrap.LoadClientTLSRuntime(
				serverName,
				resolveStorerTLSPaths(cfg, cfg.Storer.TLSCAFilePaths),
				cfg.ResolveTLSPath(cfg.Storer.TLSCertFilePath),
				cfg.ResolveTLSPath(cfg.Storer.TLSKeyFilePath),
			)
			return err
		}
		return nil
	}
	if err := loadTLS(); err != nil {
		_ = prepared.Close()
		return nil, fmt.Errorf("load tls runtime: %w", err)
	}
	return newRoleRuntimeWithPrepared(cfg, prepared, serverTLS, clientTLS)
}

func NewRoleRuntimeWithTLS(cfg config.StorerConfig, serverTLS *bootstrap.ServerTLSRuntime, clientTLS *bootstrap.ClientTLSRuntime) (*RoleRuntime, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	prepared, err := backend.Prepare(cfg)
	if err != nil {
		return nil, err
	}
	return newRoleRuntimeWithPrepared(cfg, prepared, serverTLS, clientTLS)
}

func newRoleRuntimeWithPrepared(cfg config.StorerConfig, prepared *backend.Prepared, serverTLS *bootstrap.ServerTLSRuntime, clientTLS *bootstrap.ClientTLSRuntime) (*RoleRuntime, error) {
	core, err := NewCore(prepared, CoreConfig{
		ClaimCodeRW: cfg.ClaimCodeRW,
		ClaimCodeRO: cfg.ClaimCodeRO,
	})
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
	if r == nil || r.runtime == nil {
		return nil
	}
	runErr := r.runtime.Run(ctx)
	closeErr := r.Close()
	if runErr != nil && closeErr != nil {
		return errors.Join(runErr, closeErr)
	}
	if runErr != nil {
		return runErr
	}
	return closeErr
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

var (
	newWholeRuntime = func(cfg config.StorerConfig, core *Core, serverTLS *bootstrap.ServerTLSRuntime) (Runtime, error) {
		return NewWholeRuntime(cfg, core, serverTLS)
	}
	newStorerRuntime = func(cfg config.StorerConfig, core *Core, clientTLS *bootstrap.ClientTLSRuntime) (Runtime, error) {
		return NewStorerRuntime(cfg, core, clientTLS)
	}
)

func newRuntimeForRole(cfg config.StorerConfig, core *Core, serverTLS *bootstrap.ServerTLSRuntime, clientTLS *bootstrap.ClientTLSRuntime) (Runtime, error) {
	switch cfg.Role {
	case config.StorerRoleWhole:
		return newWholeRuntime(cfg, core, serverTLS)
	case config.StorerRoleStorer:
		return newStorerRuntime(cfg, core, clientTLS)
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

func linkProtoConfig(cfg config.StorerConfig) proto.DataPlaneConfig {
	return proto.DataPlaneConfig{
		CompressionEnabled: cfg.Network.CompressionEnabled(),
	}
}

type storerLinkWorker struct {
	label           string
	linkRuntime     *link.LinkRuntime
	retryInterval   time.Duration
	logf            func(format string, args ...any)
	reconnectingLog bool
}

func newStorerLinkWorker(label string, linkRuntime *link.LinkRuntime) *storerLinkWorker {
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
		if err != nil && link.IsBootstrapFatal(err) {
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
