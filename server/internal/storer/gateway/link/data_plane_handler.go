package gateway

import (
	"context"
	"fmt"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	storegateway "yumedisk/server/internal/storer/gateway"
	"yumedisk/server/internal/transport"
)

type dataPlaneHandler struct {
	connectionID uint64
	dataPlane    *storegateway.SessionDataPlane
	watchdog     *linkHeartbeatWatchdog
}

func newDataPlaneHandler(
	connectionID uint64,
	sessions *session.Service,
	watchdog *linkHeartbeatWatchdog,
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

func (h *dataPlaneHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, fmt.Errorf("storer connection %d parse header: %w", h.connectionID, err)
	}
	if header.Flags == proto.FlagNotice {
		if err := proto.ValidateNoticeHeader(header); err != nil {
			return nil, fmt.Errorf("storer connection %d validate notice: %w", h.connectionID, err)
		}
	} else if err := proto.ValidateRequestHeader(header); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	return h.handleFrame(transport.Frame{
		Payload: payload,
		Header:  header,
		Body:    payload[proto.HeaderSize:],
	})
}

func (h *dataPlaneHandler) HandleFrame(frame transport.Frame) ([]byte, error) {
	return h.handleFrame(frame)
}

func (h *dataPlaneHandler) handleFrame(frame transport.Frame) ([]byte, error) {
	header := frame.Header
	body := frame.Body

	if header.Flags == proto.FlagNotice {
		switch header.OpCode {
		case proto.OpSessionCloseNotice:
			return h.handleSessionCloseNotice(header, body)
		default:
			return nil, fmt.Errorf("storer connection %d unsupported notice op: %d", h.connectionID, header.OpCode)
		}
	}

	if err := proto.ValidateRequestHeader(header); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	switch header.OpCode {
	case proto.OpSessionOpen:
		return h.handleSessionOpen(header, body)
	case proto.OpSessionDescribe:
		return h.handleSessionDescribe(header, body)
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

func (h *dataPlaneHandler) HandlePayloadContext(ctx context.Context, payload []byte) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	if header.Flags == proto.FlagNotice {
		if err := proto.ValidateNoticeHeader(header); err != nil {
			return nil, err
		}
	} else if err := proto.ValidateRequestHeader(header); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	return h.HandleFrameContext(ctx, transport.Frame{
		Payload: payload,
		Header:  header,
		Body:    payload[proto.HeaderSize:],
	})
}

func (h *dataPlaneHandler) HandleFrameContext(ctx context.Context, frame transport.Frame) ([]byte, error) {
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
		status, responseBody, roundTripErr := h.dataPlane.RoundTripContext(ctx, header.SessionID, header.OpCode, body)
		if roundTripErr != nil {
			return nil, roundTripErr
		}
		response, err = proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
	default:
		response, err = h.handleFrame(frame)
	}
	if err != nil {
		return nil, err
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	return response, nil
}

func (h *dataPlaneHandler) handleSessionOpen(header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID != 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	compactVersions, err := proto.ParseCompactVersions(body)
	if err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadBody), nil
	}

	openResult, err := h.dataPlane.Open(h.connectionID, compactVersions)
	if err != nil {
		return proto.BuildErrorResponse(header, storegateway.MapSessionErrorStatus(err)), nil
	}
	responseBody := proto.BuildSessionOpenResponseBody(
		openResult.SelectedCompactVersion,
		openResult.ServerCompactVersions,
		openResult.Warning,
	)
	return proto.BuildResponseWithSessionID(header, proto.StatusOK, openResult.SessionID, responseBody), nil
}

func (h *dataPlaneHandler) handleSessionDescribe(header proto.Header, body []byte) ([]byte, error) {
	status, responseBody := h.dataPlane.RoundTrip(header.SessionID, proto.OpSessionDescribe, body)
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
}

func (h *dataPlaneHandler) handleLinkHeartbeat(header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID != 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	nonce, err := proto.ParseLinkHeartbeatBody(body)
	if err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadBody), nil
	}
	if h.watchdog != nil {
		h.watchdog.Mark()
	}
	return proto.BuildSuccessResponse(header, proto.BuildLinkHeartbeatBody(nonce)), nil
}

func (h *dataPlaneHandler) handleSessionCloseNotice(header proto.Header, body []byte) ([]byte, error) {
	if err := h.dataPlane.Close(header.SessionID, body); err != nil {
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
