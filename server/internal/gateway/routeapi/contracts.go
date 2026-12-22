// Package routeapi holds the route lookup and route session contracts shared by
// the gateway client, its auth and session subpackages, and the storer data plane.
package routeapi

import (
	"context"

	"yumedisk/server/internal/route"
	"yumedisk/server/internal/sessionio/frameclass"
)

type RouteSource interface {
	LookupRoute(diskID string) (route.Entry, bool)
}

type RouteSessionProxy interface {
	// On success Open invokes accept exactly once, before the next upstream
	// notice can be delivered. accept only records the mapping, never does I/O.
	Open(ctx context.Context, connectionID uint64, entry route.Entry, accept func(uint64)) error
	Forward(ctx context.Context, routeConnectionID, sessionID uint64, request frameclass.Frame) (uint16, []byte, error)
	CloseSession(routeConnectionID, sessionID uint64, body []byte) error
}
