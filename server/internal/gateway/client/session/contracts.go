package session

import "context"

import "yumedisk/server/internal/route"

import serversession "yumedisk/server/internal/session"

type RouteSource interface {
	LookupRoute(diskID string) (route.Entry, bool)
}

type RouteSessionProxy interface {
	Open(connectionID uint64, entry route.Entry, compactVersions []uint16) (serversession.OpenResult, error)
	RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (statusCode uint16, responseBody []byte, err error)
	SendNotice(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) error
	CloseConnection(connectionID uint64)
}

type ContextRouteSessionProxy interface {
	RoundTripContext(ctx context.Context, routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (statusCode uint16, responseBody []byte, err error)
}

type GrantRegistry interface {
	LookupDisk(authID uint64, connectionID uint64) (string, uint16, bool)
	ConsumeDisk(authID uint64) (string, bool)
}

type ConnectionState interface {
	ConnectionID() uint64
	BeginSessionOpen() error
	FinishSessionOpen() error
	FailSessionOpen()
	MarkHeartbeat()
}
