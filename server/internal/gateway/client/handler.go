package client

import (
	"context"
	"errors"
	"fmt"
	"sync"

	clientauth "yumedisk/server/internal/gateway/client/auth"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	clientsession "yumedisk/server/internal/gateway/client/session"
	"yumedisk/server/internal/proto"
)

type Handler struct {
	authenticator *clientauth.Authenticator
	sessionOpener *clientsession.Opener
	grants        *clientauth.Registry

	noticeMu                   sync.RWMutex
	sessionCloseNotifier       clientsession.CloseNotifier
	sessionDataChangedNotifier clientsession.DataChangedNotifier
}

func NewHandler(routes RouteSource, sessions RouteSessionProxy) (*Handler, error) {
	if routes == nil {
		return nil, errors.New("gateway handler requires route source")
	}
	if sessions == nil {
		return nil, errors.New("gateway handler requires route session proxy")
	}

	grants := clientauth.NewRegistry()
	authenticator, err := clientauth.NewAuthenticator(routes, grants)
	if err != nil {
		return nil, err
	}
	return &Handler{
		authenticator: authenticator,
		sessionOpener: clientsession.NewOpener(routes, sessions, grants),
		grants:        grants,
	}, nil
}

func (h *Handler) NewConnectionState(id uint64) *ConnectionState {
	return &ConnectionState{ID: id}
}

func (h *Handler) Bind(state *ConnectionState) *ConnectionHandler {
	return newConnectionHandler(h, state)
}

func (h *Handler) HandlePayload(state *ConnectionState, payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, fmt.Errorf("%w: connection %d parse header: %v", connectionpkg.ErrProtocolViolation, state.ID, err)
	}
	body := payload[proto.HeaderSize:]

	if header.Flags == proto.FlagNotice {
		if err := proto.ValidateNoticeHeader(header); err != nil {
			return nil, fmt.Errorf("%w: connection %d validate notice: %v", connectionpkg.ErrProtocolViolation, state.ID, err)
		}

		switch header.OpCode {
		case proto.OpSessionCloseNotice:
			return h.sessionOpener.HandleSessionCloseNotice(state, header, body)
		default:
			return nil, fmt.Errorf("%w: connection %d unsupported notice op: %d", connectionpkg.ErrProtocolViolation, state.ID, header.OpCode)
		}
	}

	if err := proto.ValidateRequestHeader(header); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	switch header.OpCode {
	case proto.OpAuthStart:
		return h.authenticator.HandleAuthStart(state, header, body)
	case proto.OpAuthFinish:
		return h.authenticator.HandleAuthFinish(state, header, body)
	case proto.OpSessionOpen:
		return h.sessionOpener.HandleSessionOpen(state, header, body)
	case proto.OpSessionDescribe:
		return h.sessionOpener.HandleDescribe(state, header, body)
	case proto.OpConnHeartbeat:
		return h.sessionOpener.HandleConnHeartbeat(state, header, body)
	case proto.OpReadAt:
		return h.sessionOpener.HandleRead(state, header, body)
	case proto.OpWriteAt:
		return h.sessionOpener.HandleWrite(state, header, body)
	default:
		return proto.BuildErrorResponse(header, proto.StatusUnsupportedOp), nil
	}
}

func (h *Handler) HandlePayloadContext(ctx context.Context, state *ConnectionState, payload []byte) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if header, err := proto.ParseHeader(payload); err == nil {
		body := payload[proto.HeaderSize:]
		if err := proto.ValidateRequestHeader(header); err == nil {
			switch header.OpCode {
			case proto.OpSessionDescribe:
				return h.sessionOpener.HandleDescribeContext(ctx, state, header, body)
			case proto.OpReadAt:
				return h.sessionOpener.HandleReadContext(ctx, state, header, body)
			case proto.OpWriteAt:
				return h.sessionOpener.HandleWriteContext(ctx, state, header, body)
			}
		}
	}
	response, err := h.HandlePayload(state, payload)
	if err != nil {
		return nil, err
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	return response, nil
}

func (h *Handler) CloseConnection(connectionID uint64) {
	h.CloseConnectionWithReason(connectionID, proto.SessionCloseReasonNormalClose)
}

func (h *Handler) CloseConnectionWithReason(connectionID uint64, reason uint16) {
	h.grants.CloseConnection(connectionID)
	h.sessionOpener.CloseConnectionWithReason(connectionID, reason)
}

func (h *Handler) CloseRouteConnection(routeConnectionID uint64, diskIDs []string) {
	for _, diskID := range diskIDs {
		h.grants.CloseDisk(diskID)
	}
	h.emitSessionClosed(
		h.sessionOpener.CloseRouteConnection(routeConnectionID),
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonRouteLost),
	)
}

func (h *Handler) SetSessionCloseNotifier(notifier clientsession.CloseNotifier) {
	h.noticeMu.Lock()
	h.sessionCloseNotifier = notifier
	h.noticeMu.Unlock()
}

func (h *Handler) SetSessionDataChangedNotifier(notifier clientsession.DataChangedNotifier) {
	h.noticeMu.Lock()
	h.sessionDataChangedNotifier = notifier
	h.noticeMu.Unlock()
}

func (h *Handler) NotifyRouteSessionDataChanged(routeConnectionID uint64, upstreamSessionID uint64) {
	record, ok := h.sessionOpener.LookupRouteSession(routeConnectionID, upstreamSessionID)
	if !ok {
		return
	}
	h.emitSessionDataChanged(record)
}

func (h *Handler) NotifyRouteSessionClosed(routeConnectionID uint64, upstreamSessionID uint64, body []byte) {
	record, ok := h.sessionOpener.CloseRouteSession(routeConnectionID, upstreamSessionID)
	if !ok {
		return
	}
	h.emitSessionClosed([]clientsession.Record{record}, body)
}

func (h *Handler) closeRouteConnectionSessions(routeConnectionID uint64, diskIDs []string) []clientsession.Record {
	for _, diskID := range diskIDs {
		h.grants.CloseDisk(diskID)
	}
	return h.sessionOpener.CloseRouteConnection(routeConnectionID)
}

func (h *Handler) emitSessionClosed(records []clientsession.Record, body []byte) {
	if len(records) == 0 {
		return
	}

	h.noticeMu.RLock()
	notifier := h.sessionCloseNotifier
	h.noticeMu.RUnlock()
	if notifier == nil {
		return
	}
	for _, record := range records {
		notifier.NotifySessionClosed(record.ID, record.ClientConnectionID, body)
	}
}

func (h *Handler) emitSessionDataChanged(record clientsession.Record) {
	h.noticeMu.RLock()
	notifier := h.sessionDataChangedNotifier
	h.noticeMu.RUnlock()
	if notifier == nil {
		return
	}
	notifier.NotifySessionDataChanged(record.ID, record.ClientConnectionID)
}
