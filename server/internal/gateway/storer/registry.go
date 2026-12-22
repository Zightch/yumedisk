package storer

import (
	"net"
	"time"

	"yumedisk/server/internal/route"
)

type RouteEvents interface {
	CloseRouteConnection(routeConnectionID uint64)
	NotifyRouteSessionClosed(routeConnectionID, upstreamSessionID uint64, body []byte)
	NotifyRouteSessionDataChanged(routeConnectionID, upstreamSessionID uint64)
}

type Registry struct {
	routes *route.Registry
	links  *connectionRegistry
	events RouteEvents
}

func NewRegistry() *Registry {
	return &Registry{
		routes: route.NewRegistry(),
		links:  newConnectionRegistry(),
	}
}

// BindEvents completes the Gateway wiring before either listener starts.
func (r *Registry) BindEvents(events RouteEvents) { r.events = events }

func (r *Registry) LookupRoute(diskID string) (route.Entry, bool) {
	// Register reserves the disk ID first. Do not publish a usable route
	// until RegisterAck has entered the writer ahead of any SessionOpen.
	entry, ok := r.routes.LookupRoute(diskID)
	if !ok {
		return route.Entry{}, false
	}
	link, ok := r.links.Lookup(entry.ConnectionID)
	if !ok || !link.registered.Load() {
		return route.Entry{}, false
	}
	return entry, true
}

func (r *Registry) AttachConnectionWithWriteTimeout(connectionID uint64, conn net.Conn, writeTimeout time.Duration) *connection {
	return r.links.AttachWithWriteTimeout(connectionID, conn, writeTimeout)
}

func (r *Registry) DisconnectConnection(connectionID uint64) {
	disconnected := r.routes.DisconnectConnection(connectionID)
	conn := r.links.Remove(connectionID)
	handler := r.events
	if handler != nil && len(disconnected) > 0 {
		handler.CloseRouteConnection(connectionID)
	}
	if conn != nil {
		conn.closePending()
	}
}

func (r *Registry) NotifyRouteSessionClosed(routeConnectionID uint64, upstreamSessionID uint64, body []byte) {
	handler := r.events
	if handler == nil {
		return
	}
	handler.NotifyRouteSessionClosed(routeConnectionID, upstreamSessionID, body)
}

func (r *Registry) NotifyRouteSessionDataChanged(routeConnectionID uint64, upstreamSessionID uint64) {
	handler := r.events
	if handler == nil {
		return
	}
	handler.NotifyRouteSessionDataChanged(routeConnectionID, upstreamSessionID)
}
