package link

import (
	"context"
	"fmt"

	"yumedisk/server/internal/heartbeat"
	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
	"yumedisk/server/internal/sessionstatus"
	storegateway "yumedisk/server/internal/storer/gateway"
	storersession "yumedisk/server/internal/storer/session"
)

type dataPlaneHandler struct {
	connectionID uint64
	dataPlane    *storegateway.SessionDataPlane
	runtime      *sessionio.Runtime
	watchdog     *heartbeat.Watchdog
}

func newDataPlaneHandler(
	connectionID uint64,
	sessions *storersession.Service,
	watchdog *heartbeat.Watchdog,
	dataPlaneConfig ...proto.DataPlaneConfig,
) *dataPlaneHandler {
	config := proto.DefaultDataPlaneConfig()
	if len(dataPlaneConfig) > 0 {
		config = dataPlaneConfig[0]
	}
	return &dataPlaneHandler{
		connectionID: connectionID,
		dataPlane:    storegateway.NewSessionDataPlane(sessions, config),
		watchdog:     watchdog,
	}
}

func (h *dataPlaneHandler) setRuntime(runtime *sessionio.Runtime) {
	h.runtime = runtime
}

func (h *dataPlaneHandler) HandleFrame(frame frameclass.Frame) ([]byte, error) {
	return h.handleFrame(frame)
}

func (h *dataPlaneHandler) handleFrame(frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
	body := frame.Body

	if header.Flags == proto.FlagNotice {
		switch header.OpCode {
		case proto.OpSessionCloseNotice:
			return h.handleSessionCloseNotice(header)
		default:
			return nil, fmt.Errorf("storer connection %d unsupported notice op: %d", h.connectionID, header.OpCode)
		}
	}

	switch header.OpCode {
	case proto.OpSessionOpen:
		return h.handleSessionOpen(header)
	case proto.OpSessionDescribe:
		return h.handleSessionDescribe(header, body)
	case proto.OpSessionPause:
		return h.handleSessionPause(header)
	case proto.OpSessionResume:
		return h.handleSessionResume(header)
	case proto.OpCompactRenegotiate:
		return h.handleCompactRenegotiate(header, body)
	case proto.OpLinkHeartbeat:
		return h.handleLinkHeartbeat(header, body)
	case proto.OpReadAt:
		return h.handleRead(header, body)
	case proto.OpWriteAt:
		return h.handleWrite(header, body)
	default:
		return proto.BuildErrorResponse(header, proto.StatusUnsupportedOp), nil
	}
}

func (h *dataPlaneHandler) HandleFrameContext(ctx context.Context, frame frameclass.Frame) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	header := frame.Header
	var (
		response []byte
		err      error
	)
	switch header.OpCode {
	case proto.OpReadAt, proto.OpWriteAt:
		body := frame.Body
		status, responseBody, roundTripErr := h.dataPlane.RoundTripContext(
			ctx,
			header.SessionID,
			header.OpCode,
			body,
			frame.BandwidthGbps,
			frame.AdmittedBeforePause,
		)
		if roundTripErr != nil {
			return nil, roundTripErr
		}
		response, err = proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
	default:
		response, err = h.handleFrame(frame)
	}
	if err != nil {
		if !serversession.IsSessionScoped(err) {
			return nil, err
		}
		// Session-scoped failures are carried by the error response on the
		// still-open connection; this path has no lane to interpret the
		// marker.
		return response, nil
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	return response, nil
}

func (h *dataPlaneHandler) handleSessionOpen(header proto.Header) ([]byte, error) {
	openResult, err := h.dataPlane.Open(h.connectionID)
	if err != nil {
		return proto.BuildErrorResponse(header, sessionstatus.StatusForError(err)), nil
	}
	return proto.BuildResponseWithSessionID(header, proto.StatusOK, openResult.SessionID, nil), nil
}

func (h *dataPlaneHandler) handleSessionPause(header proto.Header) ([]byte, error) {
	if h.runtime != nil {
		/* 只扣住该 session 的 data ack。预暂停的 data 帧由读循环的准入标记
		   放行，不再等调度器排空。 */
		h.runtime.SetSessionPaused(header.SessionID, true)
	}
	if err := h.dataPlane.Pause(header.SessionID); err != nil {
		if h.runtime != nil {
			h.runtime.SetSessionPaused(header.SessionID, false)
		}
		return proto.BuildErrorResponse(header, sessionstatus.StatusForError(err)), nil
	}
	return proto.BuildSuccessResponse(header, nil), nil
}

func (h *dataPlaneHandler) handleSessionResume(header proto.Header) ([]byte, error) {
	if err := h.dataPlane.Resume(header.SessionID); err != nil {
		return proto.BuildErrorResponse(header, sessionstatus.StatusForError(err)), nil
	}
	if h.runtime != nil {
		h.runtime.SetSessionPaused(header.SessionID, false)
	}
	return proto.BuildSuccessResponse(header, nil), nil
}

func (h *dataPlaneHandler) handleCompactRenegotiate(header proto.Header, body []byte) ([]byte, error) {
	// The frame classifier already validated the body; only decode it here.
	compactVersions, _ := proto.ParseCompactVersions(body)
	/* A renegotiated version may only be installed once every request admitted
	   for this session has its response enqueued. The client's 5s control budget
	   is the escape: if it drops the connection, the runtime stops and this wait
	   returns false. Reads and writes share the counter; no read-time version
	   capture is needed. */
	if h.runtime != nil && !h.runtime.WaitSessionDataIdle(header.SessionID) {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	selected, serverVersions, warning, err := h.dataPlane.Renegotiate(header.SessionID, compactVersions)
	if err != nil {
		return proto.BuildErrorResponse(header, sessionstatus.StatusForError(err)), nil
	}
	if h.runtime != nil {
		h.runtime.RewriteSessionNormalFrames(header.SessionID, writer.RewriteReadResponseToRaw)
	}
	return proto.BuildResponseWithSessionID(
		header,
		proto.StatusOK,
		header.SessionID,
		proto.BuildCompactRenegotiateResponseBody(selected, serverVersions, warning),
	), nil
}

func (h *dataPlaneHandler) handleSessionDescribe(header proto.Header, body []byte) ([]byte, error) {
	status, responseBody := h.dataPlane.RoundTrip(header.SessionID, proto.OpSessionDescribe, body)
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
}

func (h *dataPlaneHandler) handleLinkHeartbeat(header proto.Header, body []byte) ([]byte, error) {
	nonce, _ := proto.ParseLinkHeartbeatBody(body)
	if h.watchdog != nil {
		h.watchdog.Mark()
	}
	return proto.BuildSuccessResponse(header, proto.BuildLinkHeartbeatBody(nonce)), nil
}

func (h *dataPlaneHandler) handleSessionCloseNotice(header proto.Header) ([]byte, error) {
	if err := h.dataPlane.Close(header.SessionID); err != nil {
		return nil, err
	}
	return nil, nil
}

func (h *dataPlaneHandler) handleRead(header proto.Header, body []byte) ([]byte, error) {
	status, responseBody := h.dataPlane.RoundTrip(header.SessionID, proto.OpReadAt, body)
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
}

func (h *dataPlaneHandler) handleWrite(header proto.Header, body []byte) ([]byte, error) {
	status, responseBody := h.dataPlane.RoundTrip(header.SessionID, proto.OpWriteAt, body)
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
}
