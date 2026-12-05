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

// EnqueueObserver is notified when the request carried by a context has been
// handed to the next hop's ordered writer (or failed to enqueue). The gateway
// installs one on pre-pause data requests so SessionPause can wait until every
// admitted request is behind the gateway->storer writer before it is forwarded.
// Implementations must be safe to call more than once.
type EnqueueObserver interface {
	RequestEnqueued()
}

type enqueueObserverKey struct{}

// WithEnqueueObserver attaches an observer to ctx. A nil observer is ignored.
func WithEnqueueObserver(ctx context.Context, observer EnqueueObserver) context.Context {
	if observer == nil {
		return ctx
	}
	return context.WithValue(ctx, enqueueObserverKey{}, observer)
}

// NotifyRequestEnqueued reports that the request carried by ctx has reached
// the next hop's writer. It is a no-op when ctx has no observer.
func NotifyRequestEnqueued(ctx context.Context) {
	if ctx == nil {
		return
	}
	observer, _ := ctx.Value(enqueueObserverKey{}).(EnqueueObserver)
	if observer != nil {
		observer.RequestEnqueued()
	}
}
