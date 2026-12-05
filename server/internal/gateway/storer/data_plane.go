package storer

import (
	"context"

	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/writer"
	"yumedisk/server/internal/sessionstatus"
)

type dataPlane struct {
	links *activeLinks
}

func (r *Registry) DataPlane() routeapi.RouteSessionProxy {
	return &dataPlane{links: r.links}
}

func (p *dataPlane) Open(_ uint64, entry route.Entry) (session.OpenResult, error) {
	conn, ok := p.links.Lookup(entry.ConnectionID)
	if !ok {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}

	req := make([]byte, proto.HeaderSize)
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpSessionOpen,
		RequestID:       1,
	}, req)

	resp, err := conn.roundTripUrgentControl(req)
	if err != nil {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	header, err := proto.ParseHeader(resp)
	if err != nil {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	if header.OpCode != proto.OpSessionOpen {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	if header.StatusCode != proto.StatusOK {
		return session.OpenResult{}, sessionstatus.ErrorForStatus(header.StatusCode)
	}
	if header.SessionID == 0 {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	return session.OpenResult{SessionID: header.SessionID}, nil
}

func (p *dataPlane) RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	return p.roundTrip(context.Background(), routeConnectionID, sessionID, opCode, body)
}

func (p *dataPlane) RoundTripContext(ctx context.Context, routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte, _ float64) (uint16, []byte, error) {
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
	// SessionPause must travel on the normal (FIFO) lane so the storer reads it
	// after every data request admitted before the pause. Resume and compact
	// renegotiation stay urgent: the client serializes controls, so the earlier
	// pause (and its data) is already on the wire before they are sent.
	if opCode == proto.OpSessionPause {
		return conn.roundTripWithContext(ctx, req)
	}
	// The control-frame list is owned by the writer; every opcode it marks as
	// urgent must leave the gateway on the urgent lane. Business frames keep
	// using the normal lane.
	if writer.IsUrgentControlPayload(req) {
		return conn.roundTripUrgentControlWithContext(ctx, req)
	}
	return conn.roundTripWithContext(ctx, req)
}
