// Package routeapi holds the route lookup and route session contracts shared by
// the gateway client, its auth and session subpackages, and the storer data plane.
package routeapi

import (
	"context"

	"yumedisk/server/internal/route"
	serversession "yumedisk/server/internal/session"
)

type RouteSource interface {
	LookupRoute(diskID string) (route.Entry, bool)
}

type RouteSessionProxy interface {
	Open(connectionID uint64, entry route.Entry) (serversession.OpenResult, error)
	RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (statusCode uint16, responseBody []byte, err error)
	SendNotice(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) error
	CloseConnection(connectionID uint64)
}

type ContextRouteSessionProxy interface {
	RoundTripContext(ctx context.Context, routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte, gbps float64) (statusCode uint16, responseBody []byte, err error)
}
