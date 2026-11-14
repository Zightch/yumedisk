package session

import (
	"context"
	"fmt"
	"sync"

	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
)

type Opener struct {
	routes   RouteSource
	sessions RouteSessionProxy
	grants   GrantRegistry
	registry *registry

	versionMu       sync.RWMutex
	sessionVersions map[uint64]uint16
}

func NewOpener(routes RouteSource, sessions RouteSessionProxy, grants GrantRegistry) *Opener {
	return &Opener{
		routes:          routes,
		sessions:        sessions,
		grants:          grants,
		registry:        newRegistry(),
		sessionVersions: make(map[uint64]uint16),
	}
}

func (o *Opener) HandleSessionOpen(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID != 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	authID, err := proto.ParseSessionOpenRequestBody(body)
	if err != nil {
		return proto.BuildErrorResponse(header, proto.StatusBadBody), nil
	}
	if err := state.BeginSessionOpen(); err != nil {
		return proto.BuildErrorResponse(header, proto.StatusInvalidRequest), nil
	}

	success := false
	defer func() {
		if !success {
			state.FailSessionOpen()
		}
	}()

	diskID, status, ok := o.grants.LookupDisk(authID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, status), nil
	}

	routeEntry, ok := o.routes.LookupRoute(diskID)
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}

	openResult, err := o.sessions.Open(state.ConnectionID(), routeEntry)
	if err != nil {
		return o.mapSessionError(header, err), nil
	}
	upstreamSessionID := openResult.SessionID

	gatewaySessionID := o.registry.Open(Record{
		ClientConnectionID: state.ConnectionID(),
		RouteConnectionID:  routeEntry.ConnectionID,
		UpstreamSessionID:  upstreamSessionID,
	})
	o.SetSessionVersion(gatewaySessionID, 0)
	if consumedDiskID, ok := o.grants.ConsumeDisk(authID); !ok || consumedDiskID != routeEntry.DiskID {
		o.registry.Close(gatewaySessionID)
		o.closeUpstreamSession(routeEntry.ConnectionID, upstreamSessionID, proto.SessionCloseReasonNormalClose)
		return proto.BuildErrorResponse(header, proto.StatusAuthIDInvalid), nil
	}
	if err := state.FinishSessionOpen(); err != nil {
		o.registry.Close(gatewaySessionID)
		o.closeUpstreamSession(routeEntry.ConnectionID, upstreamSessionID, proto.SessionCloseReasonNormalClose)
		return proto.BuildErrorResponse(header, proto.StatusInvalidRequest), nil
	}

	success = true
	return proto.BuildResponseWithSessionID(header, proto.StatusOK, gatewaySessionID, nil), nil
}

func (o *Opener) HandleDescribe(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTrip(header, body, record), nil
}

func (o *Opener) HandleDescribeContext(ctx context.Context, state ConnectionState, header proto.Header, body []byte, gbps float64) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTripContext(ctx, header, body, record, gbps)
}

func (o *Opener) HandleConnHeartbeat(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID != 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	if len(body) != 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadBody), nil
	}
	state.MarkHeartbeat()
	return proto.BuildSuccessResponse(header, nil), nil
}

func (o *Opener) HandleSessionCloseNotice(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID == 0 {
		return nil, fmt.Errorf("%w: session close notice requires session id", connectionpkg.ErrProtocolViolation)
	}
	if _, err := proto.ParseSessionCloseNoticeBody(body); err != nil {
		return nil, fmt.Errorf("%w: session close notice body: %v", connectionpkg.ErrProtocolViolation, err)
	}

	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return nil, nil
	}

	o.registry.Close(header.SessionID)
	o.ForgetSessionVersion(header.SessionID)
	if err := o.sessions.SendNotice(record.RouteConnectionID, record.UpstreamSessionID, header.OpCode, body); err != nil {
		return nil, fmt.Errorf("session close notice proxy: %w", err)
	}
	return nil, nil
}

// HandleSessionControl proxies pause, resume and compact renegotiation to the
// storer that owns the session state.
func (o *Opener) HandleSessionControl(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTrip(header, body, record), nil
}

// SetSessionVersion records the compact version the upstream selected for a
// gateway session. The gateway writer uses it to decode queued read responses
// when a renegotiation switches versions.
func (o *Opener) SetSessionVersion(sessionID uint64, version uint16) {
	o.versionMu.Lock()
	o.sessionVersions[sessionID] = version
	o.versionMu.Unlock()
}

func (o *Opener) SessionVersion(sessionID uint64) uint16 {
	o.versionMu.RLock()
	version := o.sessionVersions[sessionID]
	o.versionMu.RUnlock()
	return version
}

func (o *Opener) ForgetSessionVersion(sessionID uint64) {
	o.versionMu.Lock()
	delete(o.sessionVersions, sessionID)
	o.versionMu.Unlock()
}

func (o *Opener) HandleRead(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTrip(header, body, record), nil
}

func (o *Opener) HandleReadContext(ctx context.Context, state ConnectionState, header proto.Header, body []byte, gbps float64) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTripContext(ctx, header, body, record, gbps)
}

func (o *Opener) HandleWrite(state ConnectionState, header proto.Header, body []byte) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}

	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTrip(header, body, record), nil
}

func (o *Opener) HandleWriteContext(ctx context.Context, state ConnectionState, header proto.Header, body []byte, gbps float64) ([]byte, error) {
	if header.SessionID == 0 {
		return proto.BuildErrorResponse(header, proto.StatusBadHeader), nil
	}
	record, ok := o.registry.LookupOwned(header.SessionID, state.ConnectionID())
	if !ok {
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	return o.handleProxyRoundTripContext(ctx, header, body, record, gbps)
}

func (o *Opener) CloseConnection(connectionID uint64) {
	o.CloseConnectionWithReason(connectionID, proto.SessionCloseReasonNormalClose)
}

func (o *Opener) CloseConnectionWithReason(connectionID uint64, reason uint16) {
	for _, record := range o.registry.CloseConnection(connectionID) {
		o.ForgetSessionVersion(record.ID)
		o.closeUpstreamSession(record.RouteConnectionID, record.UpstreamSessionID, reason)
	}
	o.sessions.CloseConnection(connectionID)
}

func (o *Opener) CloseRouteConnection(routeConnectionID uint64) []Record {
	records := o.registry.CloseRouteConnection(routeConnectionID)
	for _, record := range records {
		o.ForgetSessionVersion(record.ID)
	}
	return records
}

func (o *Opener) LookupRouteSession(routeConnectionID uint64, upstreamSessionID uint64) (Record, bool) {
	return o.registry.LookupRouteSession(routeConnectionID, upstreamSessionID)
}

func (o *Opener) CloseRouteSession(routeConnectionID uint64, upstreamSessionID uint64) (Record, bool) {
	return o.registry.CloseRouteSession(routeConnectionID, upstreamSessionID)
}

func (o *Opener) handleProxyRoundTrip(header proto.Header, body []byte, record Record) []byte {
	status, responseBody, err := o.sessions.RoundTrip(
		record.RouteConnectionID,
		record.UpstreamSessionID,
		header.OpCode,
		body,
	)
	if err != nil {
		o.registry.Close(header.SessionID)
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable)
	}
	if status == proto.StatusSessionUnavailable {
		o.registry.Close(header.SessionID)
	}
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody)
}

func (o *Opener) handleProxyRoundTripContext(ctx context.Context, header proto.Header, body []byte, record Record, gbps float64) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	status := uint16(proto.StatusSessionUnavailable)
	var responseBody []byte
	var err error
	if proxy, ok := o.sessions.(ContextRouteSessionProxy); ok {
		status, responseBody, err = proxy.RoundTripContext(ctx, record.RouteConnectionID, record.UpstreamSessionID, header.OpCode, body, gbps)
	} else {
		status, responseBody, err = o.sessions.RoundTrip(record.RouteConnectionID, record.UpstreamSessionID, header.OpCode, body)
	}
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		o.registry.Close(header.SessionID)
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable), nil
	}
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}
	if status == proto.StatusSessionUnavailable {
		o.registry.Close(header.SessionID)
	}
	return proto.BuildResponseWithSessionID(header, status, header.SessionID, responseBody), nil
}

func (o *Opener) closeUpstreamSession(routeConnectionID uint64, upstreamSessionID uint64, reason uint16) {
	_ = o.sessions.SendNotice(
		routeConnectionID,
		upstreamSessionID,
		proto.OpSessionCloseNotice,
		proto.BuildSessionCloseNoticeBody(reason),
	)
}

func (o *Opener) mapSessionError(header proto.Header, err error) []byte {
	switch err {
	case serversession.ErrSessionUnavailable:
		return proto.BuildErrorResponse(header, proto.StatusSessionUnavailable)
	case serversession.ErrSessionOpenRejected:
		return proto.BuildErrorResponse(header, proto.StatusSessionOpenRejected)
	case serversession.ErrCompactVersionMismatch:
		return proto.BuildErrorResponse(header, proto.StatusCompressionVersionMismatch)
	case serversession.ErrReadOnly:
		return proto.BuildErrorResponse(header, proto.StatusIOReadOnly)
	case serversession.ErrIOLimit:
		return proto.BuildErrorResponse(header, proto.StatusIOLarge)
	case serversession.ErrOutOfRange:
		return proto.BuildErrorResponse(header, proto.StatusIOOutOfRange)
	case serversession.ErrIOFailed:
		return proto.BuildErrorResponse(header, proto.StatusIOFailed)
	default:
		return proto.BuildErrorResponse(header, proto.StatusIOFailed)
	}
}
