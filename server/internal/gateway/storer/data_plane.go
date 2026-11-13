package storer

import (
	"context"

	gatewayclient "yumedisk/server/internal/gateway/client"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
)

type dataPlane struct {
	links *activeLinks
}

func (r *Registry) DataPlane() gatewayclient.RouteSessionProxy {
	return &dataPlane{links: r.links}
}

func (p *dataPlane) Open(_ uint64, entry route.Entry, compactVersions []uint16) (session.OpenResult, error) {
	conn, ok := p.links.Lookup(entry.ConnectionID)
	if !ok {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}

	body := proto.BuildCompactVersionsBody(compactVersions)
	req := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpSessionOpen,
		RequestID:       1,
	}, req)
	copy(req[proto.HeaderSize:], body)

	resp, err := conn.roundTripUrgentControl(req)
	if err != nil {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	header, err := proto.ParseHeader(resp)
	if err != nil {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	if err := proto.ValidateResponseHeader(header); err != nil {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	if header.OpCode != proto.OpSessionOpen {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	if header.StatusCode != proto.StatusOK {
		return session.OpenResult{}, mapResponseStatus(header.StatusCode)
	}
	if len(resp) < proto.HeaderSize {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	selected, serverVersions, warning, err := proto.ParseSessionOpenResponseBody(resp[proto.HeaderSize:])
	if err != nil {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	return session.OpenResult{
		SessionID:              header.SessionID,
		SelectedCompactVersion: selected,
		ServerCompactVersions:  serverVersions,
		Warning:                warning,
	}, nil
}

func (p *dataPlane) RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	return p.roundTrip(context.Background(), routeConnectionID, sessionID, opCode, body)
}

func (p *dataPlane) RoundTripContext(ctx context.Context, routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	return p.roundTrip(ctx, routeConnectionID, sessionID, opCode, body)
}

func (p *dataPlane) roundTrip(ctx context.Context, routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	conn, ok := p.links.Lookup(routeConnectionID)
	if !ok {
		return proto.StatusSessionUnavailable, nil, nil
	}

	resp, err := p.roundTripDataContext(ctx, conn, opCode, sessionID, body)
	if err != nil {
		return proto.StatusSessionUnavailable, nil, nil
	}
	header, err := proto.ParseHeader(resp)
	if err != nil {
		return proto.StatusSessionUnavailable, nil, nil
	}
	if err := proto.ValidateResponseHeader(header); err != nil {
		return proto.StatusSessionUnavailable, nil, nil
	}
	if header.OpCode != opCode {
		return proto.StatusSessionUnavailable, nil, nil
	}
	responseBody := make([]byte, len(resp)-proto.HeaderSize)
	copy(responseBody, resp[proto.HeaderSize:])
	return header.StatusCode, responseBody, nil
}

func (p *dataPlane) SendNotice(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) error {
	conn, ok := p.links.Lookup(routeConnectionID)
	if !ok {
		return nil
	}
	return conn.sendNotice(sessionID, opCode, body)
}

func (p *dataPlane) CloseConnection(uint64) {}

func (p *dataPlane) roundTripData(conn *connection, opCode uint8, sessionID uint64, body []byte) ([]byte, error) {
	return p.roundTripDataContext(context.Background(), conn, opCode, sessionID, body)
}

func (p *dataPlane) roundTripDataContext(ctx context.Context, conn *connection, opCode uint8, sessionID uint64, body []byte) ([]byte, error) {
	req := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       1,
		SessionID:       sessionID,
	}, req)
	copy(req[proto.HeaderSize:], body)
	if opCode == proto.OpSessionDescribe {
		return conn.roundTripUrgentControlWithContext(ctx, req)
	}
	return conn.roundTripWithContext(ctx, req)
}

func mapResponseStatus(status uint16) error {
	switch status {
	case proto.StatusIOReadOnly:
		return session.ErrReadOnly
	case proto.StatusIOLarge:
		return session.ErrIOLimit
	case proto.StatusIOOutOfRange:
		return session.ErrOutOfRange
	case proto.StatusIOFailed:
		return session.ErrIOFailed
	case proto.StatusSessionUnavailable:
		return session.ErrSessionUnavailable
	case proto.StatusSessionOpenRejected:
		return session.ErrSessionOpenRejected
	case proto.StatusCompressionVersionMismatch:
		return session.ErrCompactVersionMismatch
	default:
		return session.ErrSessionUnavailable
	}
}
