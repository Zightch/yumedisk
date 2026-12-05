package gateway

import (
	"context"
	"fmt"

	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	storersession "yumedisk/server/internal/storer/session"
)

type LocalExport interface {
	DiskID() string
	ReadOnly() bool
	SessionService() *storersession.Service
	RouteEntry(routeTarget string, connectionID uint64) route.Entry
}

type RouteSessionDataChangedHandler interface {
	NotifyRouteSessionDataChanged(routeConnectionID uint64, upstreamSessionID uint64)
}

type LocalAdapter struct {
	exportsByRoute      map[uint64]LocalExport
	dataPlanesByRoute   map[uint64]*SessionDataPlane
	routes              *route.Registry
	roRouteConnectionID uint64
	dataChangedHandler  RouteSessionDataChangedHandler
}

func NewLocalAdapter(exports []LocalExport, dataPlaneConfig ...proto.DataPlaneConfig) (*LocalAdapter, error) {
	if len(exports) == 0 {
		return nil, fmt.Errorf("local adapter requires at least one export")
	}
	config := proto.DefaultDataPlaneConfig()
	if len(dataPlaneConfig) > 0 {
		config = dataPlaneConfig[0]
	}

	routes := route.NewRegistry()
	exportsByRoute := make(map[uint64]LocalExport, len(exports))
	dataPlanesByRoute := make(map[uint64]*SessionDataPlane, len(exports))
	var roRouteConnectionID uint64
	for index, export := range exports {
		if export == nil {
			return nil, fmt.Errorf("local adapter export %d must not be nil", index)
		}
		routeConnectionID := uint64(index + 1)
		entry := export.RouteEntry("embedded://whole/"+export.DiskID(), routeConnectionID)
		if err := routes.Register(entry); err != nil {
			return nil, err
		}
		exportsByRoute[routeConnectionID] = export
		dataPlanesByRoute[routeConnectionID] = NewSessionDataPlane(export.SessionService(), config)
		if export.ReadOnly() {
			roRouteConnectionID = routeConnectionID
		}
	}

	return &LocalAdapter{
		exportsByRoute:      exportsByRoute,
		dataPlanesByRoute:   dataPlanesByRoute,
		routes:              routes,
		roRouteConnectionID: roRouteConnectionID,
	}, nil
}

func (b *LocalAdapter) LookupRoute(diskID string) (route.Entry, bool) {
	return b.routes.LookupRoute(diskID)
}

func (b *LocalAdapter) SetDataChangedHandler(handler RouteSessionDataChangedHandler) {
	b.dataChangedHandler = handler
}

func (b *LocalAdapter) NotifySessionDataChanged(sessionID uint64) {
	if b == nil || b.roRouteConnectionID == 0 || b.dataChangedHandler == nil {
		return
	}
	b.dataChangedHandler.NotifyRouteSessionDataChanged(b.roRouteConnectionID, sessionID)
}

func (b *LocalAdapter) Open(connectionID uint64, entry route.Entry) (session.OpenResult, error) {
	dataPlane, ok := b.dataPlanesByRoute[entry.ConnectionID]
	if !ok {
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	return dataPlane.Open(connectionID)
}

func (b *LocalAdapter) RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	status, responseBody, err := b.RoundTripContext(context.Background(), routeConnectionID, sessionID, opCode, body, 0)
	return status, responseBody, err
}

func (b *LocalAdapter) RoundTripContext(ctx context.Context, routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte, gbps float64) (uint16, []byte, error) {
	dataPlane, ok := b.dataPlanesByRoute[routeConnectionID]
	if !ok {
		return proto.StatusSessionUnavailable, nil, nil
	}
	status, responseBody, err := dataPlane.RoundTripContext(
		ctx,
		sessionID,
		opCode,
		body,
		gbps,
		session.AdmittedBeforePause(ctx),
	)
	// The embedded route has no separate writer queue, so the local round trip
	// is the closest equivalent of "enqueued on the next hop". Report it for
	// the gateway pause barrier; no-op for requests without an observer.
	routeapi.NotifyRequestEnqueued(ctx)
	return status, responseBody, err
}

func (b *LocalAdapter) SendNotice(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) error {
	dataPlane, ok := b.dataPlanesByRoute[routeConnectionID]
	if !ok {
		return nil
	}

	switch opCode {
	case proto.OpSessionCloseNotice:
		return dataPlane.Close(sessionID)
	default:
		return fmt.Errorf("unsupported local adapter notice op: %d", opCode)
	}
}

func (b *LocalAdapter) CloseConnection(connectionID uint64) {
	for _, export := range b.exportsByRoute {
		export.SessionService().CloseConnection(connectionID)
	}
}
