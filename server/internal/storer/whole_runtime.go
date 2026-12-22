package storer

import (
	"context"
	"errors"
	"fmt"
	"net"
	"sync/atomic"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	gatewayclient "yumedisk/server/internal/gateway/client"
	"yumedisk/server/internal/proto"
	storegateway "yumedisk/server/internal/storer/gateway"
)

type WholeRuntime struct {
	cfg      config.StorerConfig
	gateway  *gatewayclient.Handler
	nextConn atomic.Uint64

	clientTLS *bootstrap.ServerTLSRuntime
}

func NewWholeRuntime(cfg config.StorerConfig, core *Core, clientTLS *bootstrap.ServerTLSRuntime) (*WholeRuntime, error) {
	if cfg.Role != config.StorerRoleWhole {
		return nil, fmt.Errorf("whole runtime requires role=%q", config.StorerRoleWhole)
	}
	if core == nil {
		return nil, errors.New("whole runtime requires non-nil core")
	}

	exports := make([]storegateway.LocalExport, 0, len(core.ExportIDs()))
	for _, exportID := range core.ExportIDs() {
		export, ok := core.Export(exportID)
		if !ok {
			return nil, fmt.Errorf("whole runtime missing export %q", exportID)
		}
		exports = append(exports, export)
	}

	dataPlaneConfig := proto.DataPlaneConfig{CompressionEnabled: cfg.Network.CompressionEnabled()}
	backend, err := storegateway.NewLocalAdapter(exports, dataPlaneConfig)
	if err != nil {
		return nil, err
	}
	notices := gatewayclient.NewNoticeRuntime("whole client")
	gatewayHandler, err := gatewayclient.NewHandler(backend, backend, notices)
	if err != nil {
		return nil, err
	}
	backend.SetDataChangedHandler(gatewayHandler)
	core.SetDataChangedNotifier(backend)

	runtime := &WholeRuntime{
		cfg:       cfg,
		gateway:   gatewayHandler,
		clientTLS: clientTLS,
	}
	return runtime, nil
}

func (r *WholeRuntime) ListenAddr() string {
	return r.cfg.Whole.ListenAddr
}

func (r *WholeRuntime) Run(ctx context.Context) error {
	listener, err := net.Listen("tcp", r.cfg.Whole.ListenAddr)
	if err != nil {
		return fmt.Errorf("listen on %s: %w", r.cfg.Whole.ListenAddr, err)
	}
	defer listener.Close()

	return r.gateway.Serve(ctx, listener, r.clientTLS, func() uint64 { return r.nextConn.Add(1) })
}
