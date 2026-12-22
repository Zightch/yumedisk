package client

import (
	"context"
	"net"
	"yumedisk/server/internal/bootstrap"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	"yumedisk/server/internal/sessionio"
)

// NewClientConnectionHooks builds the hooks every client-facing transport uses:
// the client heartbeat watchdog and the matching write timeout.
func NewClientConnectionHooks(
	logPrefix string,
	tlsRuntime *bootstrap.ServerTLSRuntime,
	onRuntimeReady func(runtime *sessionio.Runtime, state *connectionpkg.State),
	onClosed func(state *connectionpkg.State),
) connectionpkg.Hooks {
	return connectionpkg.Hooks{
		LogPrefix:      logPrefix,
		WriteTimeout:   clientHeartbeatTimeout,
		OnRuntimeReady: onRuntimeReady,
		OnClosed:       onClosed,
		WatchdogFactory: func() connectionpkg.Watchdog {
			return newClientHeartbeatWatchdog(clientHeartbeatTimeout)
		},
		TLSRuntime: tlsRuntime,
	}
}

// Serve is shared by the remote Gateway and the embedded Whole role.
func (h *Handler) Serve(ctx context.Context, listener net.Listener, tls *bootstrap.ServerTLSRuntime, nextID func() uint64) error {
	hooks := NewClientConnectionHooks(h.notices.prefix(), tls,
		func(r *sessionio.Runtime, state *connectionpkg.State) { h.BindRuntime(state.ID, r) },
		func(state *connectionpkg.State) { h.UnbindRuntime(state.ID) })
	return ServeClientListener(ctx, listener, h.notices.prefix(), nextID, func(ctx context.Context, id uint64, c net.Conn) {
		connectionpkg.ServeAcceptedConnection(ctx, c, h, id, hooks)
	})
}
