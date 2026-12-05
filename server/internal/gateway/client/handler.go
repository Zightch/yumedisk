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
// gateway must answer pause/resume/renegotiate inside it. Pause no longer
// drains locally: the read loop classifies frames as before/after pause, so
// the budget only covers the storer round trip.
const controlRequestBudget = 5 * time.Second

type Handler struct {
	authenticator *clientauth.Authenticator
	sessionOpener *clientsession.Opener
	grants        *clientauth.Registry

	barrierMu sync.Mutex
	barriers  map[uint64]*enqueueBarrier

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
		barriers:      make(map[uint64]*enqueueBarrier),
		notices:       notices,
	}, nil
}

func (h *Handler) NewConnectionState(id uint64) *connectionpkg.State {
	h.barrierMu.Lock()
	if h.barriers == nil {
		h.barriers = make(map[uint64]*enqueueBarrier)
	}
	h.barriers[id] = newEnqueueBarrier()
	h.barrierMu.Unlock()
	return &connectionpkg.State{ID: id}
}

func (h *Handler) barrierFor(connectionID uint64) *enqueueBarrier {
	h.barrierMu.Lock()
	barrier := h.barriers[connectionID]
	h.barrierMu.Unlock()
	return barrier
}

// ensureBarrier returns the connection's enqueue barrier, creating it on first
// use. Production connections are built by the transport (see
// connection.ServeAcceptedConnection), not by NewConnectionState, so BindRuntime
// is the point where every real client connection gets its barrier. Repeated
// binds reuse the existing barrier instead of discarding pending admissions.
func (h *Handler) ensureBarrier(connectionID uint64) *enqueueBarrier {
	h.barrierMu.Lock()
	defer h.barrierMu.Unlock()
	if h.barriers == nil {
		h.barriers = make(map[uint64]*enqueueBarrier)
	}
	barrier := h.barriers[connectionID]
	if barrier == nil {
		barrier = newEnqueueBarrier()
		h.barriers[connectionID] = barrier
	}
	return barrier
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
	/* 预暂停准入标记只在本地代理路径上有意义；真正跨网关→storer 链路时，
	   接收端读循环会按自己的读入顺序重新标记。 */
	ctx = serversession.WithAdmittedBeforePause(ctx, frame.AdmittedBeforePause)
	/* 读循环已按读入顺序为预暂停 data 帧计数。这里把同一个计数票据挂到
	   ctx 上，由 storer RPC writer（或本地 adapter）在请求入队后销账；若请求
	   根本没走到下一跳，defer 负责兜底销账，避免 pause 屏障泄漏。 */
	if frame.AdmittedBeforePause &&
		(frame.Header.OpCode == proto.OpReadAt || frame.Header.OpCode == proto.OpWriteAt) {
		if barrier := h.barrierFor(state.ID); barrier != nil {
			ticket := &enqueueTicket{barrier: barrier, sessionID: frame.Header.SessionID}
			ctx = routeapi.WithEnqueueObserver(ctx, ticket)
			defer ticket.RequestEnqueued()
		}
	}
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

// BindRuntime gives the shared handler the per-connection transport writer and
// creates the connection's enqueue barrier. Every production connection goes
// through this path, so the pause barrier is never left inert. The connection
// index itself lives in the injected NoticeRuntime.
func (h *Handler) BindRuntime(connectionID uint64, runtime *sessionio.Runtime) {
	barrier := h.ensureBarrier(connectionID)
	runtime.SetDataAdmissionObserver(func(sessionID uint64, admittedBeforePause bool) {
		if admittedBeforePause {
			barrier.Admit(sessionID)
		}
	})
	runtime.SetVersionLookup(h.sessionOpener.SessionVersion)
	runtime.SetSessionOwnershipLookup(func(sessionID uint64) bool {
		return h.sessionOpener.OwnsSession(sessionID, connectionID)
	})
	h.notices.BindRuntime(connectionID, runtime)
}

// UnbindRuntime drops the per-connection barrier and transport binding. It is
// safe to call more than once; a later BindRuntime for the same ID creates a
// fresh barrier.
func (h *Handler) UnbindRuntime(connectionID uint64) {
	h.barrierMu.Lock()
	delete(h.barriers, connectionID)
	h.barrierMu.Unlock()
	h.notices.UnbindRuntime(connectionID)
}

func (h *Handler) runtimeFor(connectionID uint64) *sessionio.Runtime {
	return h.notices.RuntimeFor(connectionID)
}

// handleSessionControl proxies pause/resume/renegotiate upstream and applies
// the same writer gate to the client-facing connection. For pause, the gateway
// first waits until every data request admitted before the pause has been
// enqueued on the gateway->storer writer; the pause itself then travels on the
// normal (FIFO) lane, so it is written after those requests. It does not wait
// for their responses, and it does not wait for the data scheduler to go idle.
func (h *Handler) handleSessionControl(state *connectionpkg.State, header proto.Header, body []byte) ([]byte, error) {
	ctx, cancel := context.WithTimeout(context.Background(), controlRequestBudget)
	defer cancel()

	runtime := h.runtimeFor(state.ID)
	if header.OpCode == proto.OpSessionPause {
		/* 先扣住该 session 之后要发的 data ack，再等预暂停 data 请求全部进入
		   gateway→storer writer。屏障只看入队顺序，不等响应；超过 5 秒控制
		   预算就按 session 级失败返回，不关闭连接。 */
		if runtime != nil {
			runtime.SetSessionPaused(header.SessionID, true)
		}
		if barrier := h.barrierFor(state.ID); barrier != nil && !barrier.Wait(ctx, header.SessionID) {
			if runtime != nil {
				runtime.SetSessionPaused(header.SessionID, false)
			}
			return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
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
