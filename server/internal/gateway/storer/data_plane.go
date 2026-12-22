package storer

import (
	"context"

	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionstatus"
)

type dataPlane struct {
	links *connectionRegistry
}

func (r *Registry) DataPlane() routeapi.RouteSessionProxy {
	return &dataPlane{links: r.links}
}

func (p *dataPlane) Open(ctx context.Context, _ uint64, entry route.Entry, accept func(uint64)) error {
	conn, ok := p.links.Lookup(entry.ConnectionID)
	if !ok {
		return session.ErrSessionUnavailable
	}

	resp, err := conn.roundTrip(ctx, proto.OpSessionOpen, 0, nil, rpcOptions{accept: accept})
	if err != nil {
		return session.ErrSessionUnavailable
	}
	header := resp.header
	if header.StatusCode != proto.StatusOK {
		return sessionstatus.ErrorForStatus(header.StatusCode)
	}
	if header.SessionID == 0 {
		return session.ErrSessionUnavailable
	}
	return nil
}

func (p *dataPlane) Forward(ctx context.Context, routeConnectionID, sessionID uint64, request frameclass.Frame) (uint16, []byte, error) {
	conn, ok := p.links.Lookup(routeConnectionID)
	if !ok {
		return proto.StatusSessionUnavailable, nil, session.ErrSessionUnavailable
	}
	resp, err := conn.roundTrip(ctx, request.Header.OpCode, sessionID, request.Body, rpcOptions{enqueued: request.Enqueued})
	if err != nil {
		return proto.StatusSessionUnavailable, nil, err
	}
	return resp.header.StatusCode, resp.body, nil
}

func (p *dataPlane) CloseSession(routeConnectionID, sessionID uint64, body []byte) error {
	conn, ok := p.links.Lookup(routeConnectionID)
	if !ok {
		return nil
	}
	return conn.sendClose(sessionID, body)
}
