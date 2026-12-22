package link

import (
	"context"
	"fmt"

	"yumedisk/server/internal/heartbeat"
	"yumedisk/server/internal/proto"

	"yumedisk/server/internal/sessionio/frameclass"

	"yumedisk/server/internal/sessionstatus"
	storegateway "yumedisk/server/internal/storer/gateway"
	storersession "yumedisk/server/internal/storer/session"
)

type dataPlaneHandler struct {
	connectionID uint64
	dataPlane    *storegateway.SessionDataPlane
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

func (h *dataPlaneHandler) HandleFrame(ctx context.Context, frame frameclass.Frame) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	header := frame.Header
	if header.Flags == proto.FlagNotice {
		if header.OpCode != proto.OpSessionCloseNotice {
			return nil, fmt.Errorf("storer connection %d unsupported notice op: %d", h.connectionID, header.OpCode)
		}
		return nil, h.dataPlane.Close(header.SessionID)
	}
	switch header.OpCode {
	case proto.OpSessionOpen:
		return h.handleSessionOpen(ctx, header)
	case proto.OpLinkHeartbeat:
		return h.handleLinkHeartbeat(header, frame.Body)
	}
	status, body, err := h.dataPlane.Execute(ctx, header.SessionID, frame)
	if err != nil {
		return nil, err
	}
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, body), nil
}

func (h *dataPlaneHandler) handleSessionOpen(ctx context.Context, header proto.Header) ([]byte, error) {
	openResult, err := h.dataPlane.Open(h.connectionID)
	if err != nil {
		return proto.BuildErrorResponse(header, sessionstatus.StatusForError(err)), nil
	}
	if err := ctx.Err(); err != nil {
		_ = h.dataPlane.Close(openResult.SessionID)
		return nil, err
	}
	return proto.BuildResponseWithSessionID(header, proto.StatusOK, openResult.SessionID, nil), nil
}

func (h *dataPlaneHandler) handleLinkHeartbeat(header proto.Header, body []byte) ([]byte, error) {
	nonce, _ := proto.ParseLinkHeartbeatBody(body)
	if h.watchdog != nil {
		h.watchdog.Mark()
	}
	return proto.BuildSuccessResponse(header, proto.BuildLinkHeartbeatBody(nonce)), nil
}
