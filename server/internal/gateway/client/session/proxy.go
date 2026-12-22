package session

import (
	"context"
	"log"

	clientauth "yumedisk/server/internal/gateway/client/auth"
	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionstatus"
)

// Proxy owns the mapping between client sessions and route-local sessions.
type Proxy struct {
	routes   routeapi.RouteSource
	sessions routeapi.RouteSessionProxy
	grants   *clientauth.Registry
	registry *registry
	notices  CloseNotifier
}

func NewProxy(routes routeapi.RouteSource, sessions routeapi.RouteSessionProxy, grants *clientauth.Registry, notices CloseNotifier) *Proxy {
	return &Proxy{
		routes:   routes,
		sessions: sessions,
		grants:   grants,
		registry: newRegistry(),
		notices:  notices,
	}
}

func (p *Proxy) HandleSessionOpen(ctx context.Context, state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	authID, err := proto.ParseSessionOpenRequestBody(body)
	if err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadBody), nil
	}
	if err := state.BeginSessionOpen(); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusInvalidRequest), nil
	}

	var gatewaySessionID uint64
	success := false
	defer func() {
		if success {
			return
		}
		state.FailSessionOpen()
		if gatewaySessionID != 0 {
			p.CloseOwned(gatewaySessionID, state.ConnectionID(), proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose))
		}
	}()

	grant, status, ok := p.grants.Lookup(authID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, status), nil
	}

	routeEntry, ok := p.routes.LookupRoute(grant.DiskID)
	if !ok || routeEntry.ConnectionID != grant.RouteConnection {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}

	// Publish on the receiving side of the Open handoff, before a later
	// upstream close notice can overtake registration.
	err = p.sessions.Open(ctx, state.ConnectionID(), routeEntry, func(upstreamID uint64) {
		gatewaySessionID = p.registry.Open(Record{
			ClientConnectionID: state.ConnectionID(),
			RouteConnectionID:  routeEntry.ConnectionID,
			UpstreamSessionID:  upstreamID,
		})
	})
	if err != nil {
		return proto.BuildErrorResponse(header, sessionstatus.StatusForError(err)), nil
	}
	if gatewaySessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	current, live := p.routes.LookupRoute(grant.DiskID)
	if ctx.Err() != nil || !live || current.ConnectionID != routeEntry.ConnectionID || !p.OwnsSession(gatewaySessionID, state.ConnectionID()) {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	if _, ok := p.grants.Consume(authID); !ok {
		return proto.BuildErrorResponse(header, proto.StatusAuthIDInvalid), nil
	}
	if err := state.FinishSessionOpen(); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusInvalidRequest), nil
	}
	success = true
	return proto.BuildResponseWithSessionID(header, proto.StatusOK, gatewaySessionID, nil), nil
}

// CloseOwned consumes the client mapping and forwards the validated notice
// body unchanged. A concurrent route teardown can win removal, never both.
func (p *Proxy) CloseOwned(id, connectionID uint64, body []byte) {
	if record, ok := p.registry.CloseOwned(id, connectionID); ok {
		p.closeUpstreamSession(record, body)
	}
}

func (p *Proxy) OwnsSession(sessionID uint64, clientConnectionID uint64) bool {
	_, ok := p.registry.LookupOwned(sessionID, clientConnectionID)
	return ok
}

func (p *Proxy) CloseConnectionWithReason(connectionID uint64, reason uint16) {
	body := proto.BuildSessionCloseNoticeBody(reason)
	for _, record := range p.registry.CloseConnection(connectionID) {
		p.closeUpstreamSession(record, body)
	}
}

func (p *Proxy) CloseRouteConnection(routeConnectionID uint64) []Record {
	return p.registry.CloseRouteConnection(routeConnectionID)
}

func (p *Proxy) LookupRouteSession(routeConnectionID uint64, upstreamSessionID uint64) (Record, bool) {
	return p.registry.LookupRouteSession(routeConnectionID, upstreamSessionID)
}

func (p *Proxy) CloseRouteSession(routeConnectionID uint64, upstreamSessionID uint64) (Record, bool) {
	return p.registry.CloseRouteSession(routeConnectionID, upstreamSessionID)
}

func (p *Proxy) Forward(ctx context.Context, state ConnectionState, f frameclass.Frame) ([]byte, error) {
	h := f.Header
	record, ok := p.registry.LookupOwned(h.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(h, proto.StatusSessionUnavailable), nil
	}
	status, body, err := p.sessions.Forward(ctx, record.RouteConnectionID, record.UpstreamSessionID, f)
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}
	if err != nil || status == proto.StatusSessionUnavailable {
		reason := proto.SessionCloseReasonUpstreamSessionClosed
		if err != nil {
			reason = proto.SessionCloseReasonRouteLost
		}
		if removed, ok := p.registry.Close(h.SessionID); ok {
			body := proto.BuildSessionCloseNoticeBody(reason)
			p.closeUpstreamSession(removed, body)
			p.notices.NotifySessionClosed(removed.ID, removed.ClientConnectionID, body)
		}
		return proto.BuildErrorResponse(h, proto.StatusSessionUnavailable), nil
	}
	return proto.BuildResponseWithSessionID(h, status, h.SessionID, body), nil
}

func (p *Proxy) closeUpstreamSession(record Record, body []byte) {
	if err := p.sessions.CloseSession(record.RouteConnectionID, record.UpstreamSessionID, body); err != nil {
		log.Printf("route %d session %d close: %v", record.RouteConnectionID, record.UpstreamSessionID, err)
	}
}
