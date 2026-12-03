package client

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"sync"
	"time"

	clientauth "yumedisk/server/internal/gateway/client/auth"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	clientsession "yumedisk/server/internal/gateway/client/session"
	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

// controlRequestBudget mirrors the client's CONTROL_REQUEST_TIMEOUT
// (windows/network-core/src/gateway_connection.rs:84). The client drops the
// whole connection when a control request outlives this budget, so the
// gateway must answer pause/resume/renegotiate inside it. The budget covers
// both the local pause drain and the storer round trip; see handleSessionControl.
const controlRequestBudget = 5 * time.Second

type Handler struct {
	authenticator *clientauth.Authenticator
	sessionOpener *clientsession.Opener
	grants        *clientauth.Registry

	noticeMu                   sync.RWMutex
	sessionCloseNotifier       clientsession.CloseNotifier
	sessionDataChangedNotifier clientsession.DataChangedNotifier

	notices *NoticeRuntime
}

func NewHandler(routes routeapi.RouteSource, sessions routeapi.RouteSessionProxy, notices *NoticeRuntime) (*Handler, error) {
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
		sessionOpener: clientsession.NewOpener(routes, sessions, grants),
		grants:        grants,
		notices:       notices,
	}, nil
}

func (h *Handler) NewConnectionState(id uint64) *connectionpkg.State {
	return &connectionpkg.State{ID: id}
}

func (h *Handler) HandleFrame(state *connectionpkg.State, frame frameclass.Frame) ([]byte, error) {
	return h.handleParsedPayload(state, frame.Header, frame.Body)
}

func (h *Handler) handleParsedPayload(state *connectionpkg.State, header proto.Header, body []byte) ([]byte, error) {
	if header.Flags == proto.FlagNotice {
		if header.OpCode == proto.OpSessionCloseNotice {
			return h.sessionOpener.HandleSessionCloseNotice(state, header, body)
		}
		return nil, fmt.Errorf("%w: connection %d unsupported notice op: %d", connectionpkg.ErrProtocolViolation, state.ID, header.OpCode)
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
	case proto.OpSessionPause, proto.OpSessionResume, proto.OpCompactRenegotiate:
		return h.handleSessionControl(state, header, body)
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

func (h *Handler) HandleFrameContext(ctx context.Context, state *connectionpkg.State, frame frameclass.Frame) ([]byte, error) {
	return h.handleFrameContext(ctx, state, frame)
}

func (h *Handler) handleFrameContext(ctx context.Context, state *connectionpkg.State, frame frameclass.Frame) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	switch frame.Header.OpCode {
	case proto.OpSessionDescribe:
		return h.sessionOpener.HandleDescribeContext(ctx, state, frame.Header, frame.Body, frame.BandwidthGbps)
	case proto.OpReadAt:
		return h.sessionOpener.HandleReadContext(ctx, state, frame.Header, frame.Body, frame.BandwidthGbps)
	case proto.OpWriteAt:
		return h.sessionOpener.HandleWriteContext(ctx, state, frame.Header, frame.Body, frame.BandwidthGbps)
	default:
		response, err := h.handleParsedPayload(state, frame.Header, frame.Body)
		if err != nil {
			if !serversession.IsSessionScoped(err) {
				return nil, err
			}
			// Session-scoped failures are carried by the error response on
			// the still-open connection; this path has no lane to interpret
			// the marker.
			return response, nil
		}
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		return response, nil
	}
}

// BindRuntime gives the shared handler the per-connection transport writer.
// The connection index itself lives in the injected NoticeRuntime.
func (h *Handler) BindRuntime(connectionID uint64, runtime *sessionio.Runtime) {
	runtime.SetVersionLookup(h.sessionOpener.SessionVersion)
	runtime.SetSessionOwnershipLookup(func(sessionID uint64) bool {
		return h.sessionOpener.OwnsSession(sessionID, connectionID)
	})
	h.notices.BindRuntime(connectionID, runtime)
}

func (h *Handler) UnbindRuntime(connectionID uint64) {
	h.notices.UnbindRuntime(connectionID)
}

func (h *Handler) runtimeFor(connectionID uint64) *sessionio.Runtime {
	return h.notices.RuntimeFor(connectionID)
}

// handleSessionControl proxies pause/resume/renegotiate upstream and applies
// the same writer gate to the client-facing connection. PauseAck is only sent
// after this connection's admitted data tasks have enqueued their responses.
//
// The client gives a control request one budget for the whole operation, so
// the pause drain and the storer round trip share it: the deadline is created
// before the drain and the drain may consume at most PauseDrainTimeout of it.
// The remaining time (at most 5s minus the drain, so under 1s when the drain
// runs to its own limit) bounds the storer round trip.
func (h *Handler) handleSessionControl(state *connectionpkg.State, header proto.Header, body []byte) ([]byte, error) {
	ctx, cancel := context.WithTimeout(context.Background(), controlRequestBudget)
	defer cancel()

	runtime := h.runtimeFor(state.ID)
	if header.OpCode == proto.OpSessionPause && runtime != nil {
		// Drain before the upstream marks the session paused; otherwise
		// admitted data tasks that have not reached beginIO yet get 0x1204.
		runtime.SetSessionPaused(header.SessionID, true)
		drainBudget := serversession.PauseDrainTimeout
		if deadline, ok := ctx.Deadline(); ok {
			if remaining := time.Until(deadline); remaining < drainBudget {
				drainBudget = remaining
			}
		}
		if !runtime.WaitSessionIdle(header.SessionID, drainBudget) {
			runtime.SetSessionPaused(header.SessionID, false)
			return proto.BuildErrorResponse(header, proto.StatusSessionActive), fmt.Errorf(
				"%w: gateway connection %d session %d pause drain timeout",
				serversession.ErrSessionScoped, state.ID, header.SessionID,
			)
		}
	}
	response, err := h.sessionOpener.HandleSessionControlContext(ctx, state, header, body)
	if err != nil {
		if header.OpCode == proto.OpSessionPause && runtime != nil {
			runtime.SetSessionPaused(header.SessionID, false)
		}
		return nil, err
	}
	if response == nil {
		return nil, nil
	}
	responseHeader, parseErr := proto.ParseHeader(response)
	if parseErr != nil || responseHeader.StatusCode != proto.StatusOK {
		if header.OpCode == proto.OpSessionPause && runtime != nil {
			runtime.SetSessionPaused(header.SessionID, false)
		}
		return response, nil
	}
	switch header.OpCode {
	case proto.OpSessionPause:
	case proto.OpSessionResume:
		if runtime != nil {
			runtime.SetSessionPaused(header.SessionID, false)
		}
	case proto.OpCompactRenegotiate:
		responseBody := response[proto.HeaderSize:]
		if len(responseBody) >= 2 {
			h.sessionOpener.SetSessionVersion(header.SessionID, binary.BigEndian.Uint16(responseBody[:2]))
		}
		if runtime != nil {
			runtime.RewriteSessionNormalFrames(header.SessionID, writer.RewriteReadResponseToRaw)
		}
	}
	return response, nil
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
