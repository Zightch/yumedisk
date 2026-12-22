package gateway

import (
	"context"
	"fmt"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/frameclass"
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

		dataPlanesByRoute[routeConnectionID] = NewSessionDataPlane(export.SessionService(), config)
		if export.ReadOnly() {
			roRouteConnectionID = routeConnectionID
		}
	}

	return &LocalAdapter{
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

func (b *LocalAdapter) Open(ctx context.Context, connectionID uint64, entry route.Entry, accept func(uint64)) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	plane := b.dataPlanesByRoute[entry.ConnectionID]
	if plane == nil {
		return session.ErrSessionUnavailable
	}
	result, err := plane.Open(connectionID)
	if err == nil {
		accept(result.SessionID)
	}
	return err
}

func (b *LocalAdapter) Forward(ctx context.Context, routeID, sessionID uint64, request frameclass.Frame) (uint16, []byte, error) {
	plane, ok := b.dataPlanesByRoute[routeID]
	if !ok {
		return proto.StatusSessionUnavailable, nil, nil
	}
	return plane.Execute(ctx, sessionID, request)
}

func (b *LocalAdapter) CloseSession(routeID, sessionID uint64, _ []byte) error {
	if plane := b.dataPlanesByRoute[routeID]; plane != nil {
		return plane.Close(sessionID)
	}
	return nil
}
