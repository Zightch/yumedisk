package client

import (
	"context"
	"errors"
	"fmt"
	"time"

	clientauth "yumedisk/server/internal/gateway/client/auth"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	clientsession "yumedisk/server/internal/gateway/client/session"
	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

// Only renegotiate and resume have a deadline.
const controlRequestBudget = 5 * time.Second

type clientNotices interface {
	clientsession.CloseNotifier
	NotifySessionDataChanged(id, connectionID uint64)
	BindRuntime(uint64, *sessionio.Runtime)
	UnbindRuntime(uint64)
	prefix() string
}

type Handler struct {
	authenticator *clientauth.Authenticator
	sessions      *clientsession.Proxy
	grants        *clientauth.Registry
	notices       clientNotices
}

func NewHandler(routes routeapi.RouteSource, sessions routeapi.RouteSessionProxy, notices clientNotices) (*Handler, error) {
	if routes == nil {
		return nil, errors.New("gateway handler requires route source")
	}
	if sessions == nil {
		return nil, errors.New("gateway handler requires route session proxy")
	}
	if notices == nil {
		return nil, errors.New("gateway handler requires notice runtime")
	}

	grants := clientauth.NewRegistry()
	authenticator, err := clientauth.NewAuthenticator(routes, grants)
	if err != nil {
		return nil, err
	}
	return &Handler{
		authenticator: authenticator,
		sessions:      clientsession.NewProxy(routes, sessions, grants, notices),
		grants:        grants,
		notices:       notices,
	}, nil
}

func (h *Handler) HandleFrame(ctx context.Context, state *connectionpkg.State, frame frameclass.Frame) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	header, body := frame.Header, frame.Body
	if header.Flags == proto.FlagNotice {
		if header.OpCode == proto.OpSessionCloseNotice {
			h.sessions.CloseOwned(header.SessionID, state.ConnectionID(), body)
			return nil, nil
		}
		return nil, fmt.Errorf("%w: connection %d unsupported notice op: %d", connectionpkg.ErrProtocolViolation, state.ID, header.OpCode)
	}
	switch header.OpCode {
	case proto.OpAuthStart:
		return h.authenticator.HandleAuthStart(state, header, body)
	case proto.OpAuthFinish:
		return h.authenticator.HandleAuthFinish(state, header, body)
	case proto.OpSessionOpen:
		return h.sessions.HandleSessionOpen(ctx, state, header, body)
	case proto.OpConnHeartbeat:
		state.MarkHeartbeat()
		return proto.BuildSuccessResponse(header, nil), nil
	case proto.OpSessionResume, proto.OpCompactRenegotiate:
		var cancel context.CancelFunc
		ctx, cancel = context.WithTimeout(ctx, controlRequestBudget)
		defer cancel()
	case proto.OpSessionPause, proto.OpSessionDescribe, proto.OpReadAt, proto.OpWriteAt:
	default:
		return proto.BuildErrorResponse(header, proto.StatusUnsupportedOp), nil
	}
	return h.sessions.Forward(ctx, state, frame)
}

func (h *Handler) BindRuntime(id uint64, r *sessionio.Runtime) {
	r.SetSessionOwnershipLookup(func(sessionID uint64) bool { return h.sessions.OwnsSession(sessionID, id) })
	h.notices.BindRuntime(id, r)
}

func (h *Handler) UnbindRuntime(id uint64) { h.notices.UnbindRuntime(id) }

func (h *Handler) CloseConnectionWithReason(connectionID uint64, reason uint16) {
	h.grants.CloseConnection(connectionID)
	h.sessions.CloseConnectionWithReason(connectionID, reason)
}

func (h *Handler) CloseRouteConnection(routeConnectionID uint64) {
	h.grants.CloseRoute(routeConnectionID)
	records := h.sessions.CloseRouteConnection(routeConnectionID)
	h.emitSessionClosed(
		records,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonRouteLost),
	)
}

func (h *Handler) NotifyRouteSessionDataChanged(routeConnectionID uint64, upstreamSessionID uint64) {
	record, ok := h.sessions.LookupRouteSession(routeConnectionID, upstreamSessionID)
	if !ok {
		return
	}
	h.notices.NotifySessionDataChanged(record.ID, record.ClientConnectionID)
}

func (h *Handler) NotifyRouteSessionClosed(routeConnectionID uint64, upstreamSessionID uint64, body []byte) {
	record, ok := h.sessions.CloseRouteSession(routeConnectionID, upstreamSessionID)
	if !ok {
		return
	}
	h.emitSessionClosed([]clientsession.Record{record}, body)
}

func (h *Handler) emitSessionClosed(records []clientsession.Record, body []byte) {
	for _, record := range records {
		h.notices.NotifySessionClosed(record.ID, record.ClientConnectionID, body)
	}
}
