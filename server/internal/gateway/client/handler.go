package client

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"sync"

	clientauth "yumedisk/server/internal/gateway/client/auth"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	clientsession "yumedisk/server/internal/gateway/client/session"
	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
)

type Handler struct {
	authenticator *clientauth.Authenticator
	sessionOpener *clientsession.Opener
	grants        *clientauth.Registry

	noticeMu                   sync.RWMutex
	sessionCloseNotifier       clientsession.CloseNotifier
	sessionDataChangedNotifier clientsession.DataChangedNotifier

	runtimeMu sync.RWMutex
	runtimes  map[uint64]*sessionio.Runtime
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
		runtimes:      make(map[uint64]*sessionio.Runtime),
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
		if header.OpCode != proto.OpSessionCloseNotice {
			return nil, fmt.Errorf("%w: connection %d unsupported notice op: %d", connectionpkg.ErrProtocolViolation, state.ID, header.OpCode)
		}
	} else if err := proto.ValidateRequestHeader(header); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	return h.handleParsedPayload(state, header, body)
}

func (h *Handler) HandleFrame(state *ConnectionState, frame sessionio.Frame) ([]byte, error) {
	return h.handleParsedPayload(state, frame.Header, frame.Body)
}

func (h *Handler) handleParsedPayload(state *ConnectionState, header proto.Header, body []byte) ([]byte, error) {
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

func (h *Handler) HandlePayloadContext(ctx context.Context, state *ConnectionState, payload []byte) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, fmt.Errorf("%w: connection %d parse header: %v", connectionpkg.ErrProtocolViolation, state.ID, err)
	}
	body := payload[proto.HeaderSize:]
	if header.Flags == proto.FlagNotice {
		if err := proto.ValidateNoticeHeader(header); err != nil {
			return nil, fmt.Errorf("%w: connection %d validate notice: %v", connectionpkg.ErrProtocolViolation, state.ID, err)
		}
		return h.handleParsedPayload(state, header, body)
	}
	if err := proto.ValidateRequestHeader(header); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	return h.handleFrameContext(ctx, state, sessionio.Frame{
		Payload: payload,
		Header:  header,
		Body:    body,
	})
}

func (h *Handler) HandleFrameContext(ctx context.Context, state *ConnectionState, frame sessionio.Frame) ([]byte, error) {
	return h.handleFrameContext(ctx, state, frame)
}

func (h *Handler) handleFrameContext(ctx context.Context, state *ConnectionState, frame sessionio.Frame) ([]byte, error) {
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
			return nil, err
		}
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		return response, nil
	}
}

// BindRuntime gives the shared handler the per-connection transport writer.
// Whole mode and the standalone gateway both use this path; the gate itself
// lives once in sessionio.Runtime.
func (h *Handler) BindRuntime(connectionID uint64, runtime *sessionio.Runtime) {
	if runtime == nil {
		return
	}
	runtime.SetVersionLookup(h.sessionOpener.SessionVersion)
	h.runtimeMu.Lock()
	h.runtimes[connectionID] = runtime
	h.runtimeMu.Unlock()
}

func (h *Handler) UnbindRuntime(connectionID uint64) {
	h.runtimeMu.Lock()
	delete(h.runtimes, connectionID)
	h.runtimeMu.Unlock()
}

func (h *Handler) runtimeFor(connectionID uint64) *sessionio.Runtime {
	h.runtimeMu.RLock()
	runtime := h.runtimes[connectionID]
	h.runtimeMu.RUnlock()
	return runtime
}

// handleSessionControl proxies pause/resume/renegotiate upstream and applies
// the same writer gate to the client-facing connection. PauseAck is only sent
// after this connection's admitted data tasks have enqueued their responses.
func (h *Handler) handleSessionControl(state *ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	runtime := h.runtimeFor(state.ID)
	if header.OpCode == proto.OpSessionPause && runtime != nil {
		// Drain before the upstream marks the session paused; otherwise
		// admitted data tasks that have not reached beginIO yet get 0x1204.
		runtime.SetSessionPaused(header.SessionID, true)
		if !runtime.WaitSessionIdle(header.SessionID, serversession.PauseDrainTimeout) {
			runtime.SetSessionPaused(header.SessionID, false)
			return nil, fmt.Errorf("gateway connection %d pause drain timeout", state.ID)
		}
	}
	response, err := h.sessionOpener.HandleSessionControl(state, header, body)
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
			runtime.RewriteSessionNormalFrames(header.SessionID, sessionio.RewriteReadResponseToRaw)
		}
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
