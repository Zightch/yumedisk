package client

import (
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
