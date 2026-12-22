package client

import (
	"context"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/frameclass"
	storegateway "yumedisk/server/internal/storer/gateway"
	storersession "yumedisk/server/internal/storer/session"
)

type testGatewayBackend struct {
	sessions *storersession.Service
	routes   *route.Registry
}

func newTestGatewayBackend(material auth.Material, sessions *storersession.Service, diskSize uint64, readOnly bool) *testGatewayBackend {
	routes := route.NewRegistry()
	_ = routes.Register(route.Entry{
		DiskID:       material.DiskID,
		AuthVerifier: material.AuthVerifier,
		RouteTarget:  "test://local",
		ConnectionID: 0,
	})
	return &testGatewayBackend{
		sessions: sessions,
		routes:   routes,
	}
}

func (b *testGatewayBackend) LookupRoute(diskID string) (route.Entry, bool) {
	return b.routes.LookupRoute(diskID)
}

func (b *testGatewayBackend) DisconnectRoute() {
	b.routes.DisconnectConnection(0)
}

func (b *testGatewayBackend) Open(_ context.Context, connectionID uint64, _ route.Entry, accept func(uint64)) error {
	desc, err := b.sessions.Open(connectionID)
	if err != nil {
		return err
	}
	if err := b.sessions.Resume(desc.ID); err != nil {
		b.sessions.Close(desc.ID)
		return session.ErrSessionUnavailable
	}
	accept(desc.ID)
	return nil
}

func (b *testGatewayBackend) Forward(ctx context.Context, routeConnectionID, sessionID uint64, request frameclass.Frame) (uint16, []byte, error) {
	return storegateway.NewSessionDataPlane(b.sessions).Execute(ctx, sessionID, request)
}

func (b *testGatewayBackend) CloseSession(_ uint64, sessionID uint64, body []byte) error {
	if _, err := proto.ParseSessionCloseNoticeBody(body); err != nil {
		return err
	}
	b.sessions.Close(sessionID)
	return nil
}
