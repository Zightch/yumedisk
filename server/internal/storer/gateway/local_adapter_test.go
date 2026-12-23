package gateway

import (
	"bytes"
	"context"
	"os"
	"path/filepath"
	"testing"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/storage"
	storersession "yumedisk/server/internal/storer/session"
)

func TestLocalAdapterRegistersWholeRoutesForAllExports(t *testing.T) {
	t.Parallel()

	rwExport, roExport := newGatewayTestExports(t)
	backend, err := NewLocalAdapter([]LocalExport{rwExport, roExport})
	if err != nil {
		t.Fatalf("NewLocalAdapter returned error: %v", err)
	}

	rwEntry, ok := backend.LookupRoute(rwExport.DiskID())
	if !ok {
		t.Fatal("expected rw route to be registered")
	}
	roEntry, ok := backend.LookupRoute(roExport.DiskID())
	if !ok {
		t.Fatal("expected ro route to be registered")
	}
	if rwEntry.ConnectionID == roEntry.ConnectionID {
		t.Fatalf("expected distinct route connection ids, got %d", rwEntry.ConnectionID)
	}
	if rwEntry.RouteTarget != "embedded://whole/"+rwExport.DiskID() {
		t.Fatalf("unexpected rw route target: %s", rwEntry.RouteTarget)
	}
	if roEntry.RouteTarget != "embedded://whole/"+roExport.DiskID() {
		t.Fatalf("unexpected ro route target: %s", roEntry.RouteTarget)
	}
	if _, ok := backend.LookupRoute("DISK000000000000"); ok {
		t.Fatal("unexpected unrelated whole route")
	}
}

func TestLocalAdapterDispatchesByRouteConnection(t *testing.T) {
	t.Parallel()

	rwExport, roExport := newGatewayTestExports(t)
	backend, err := NewLocalAdapter([]LocalExport{rwExport, roExport})
	if err != nil {
		t.Fatalf("NewLocalAdapter returned error: %v", err)
	}

	rwEntry, ok := backend.LookupRoute(rwExport.DiskID())
	if !ok {
		t.Fatal("expected rw route")
	}
	roEntry, ok := backend.LookupRoute(roExport.DiskID())
	if !ok {
		t.Fatal("expected ro route")
	}

	var rwSessionID uint64
	err = backend.Open(context.Background(), 10, rwEntry, func(id uint64) { rwSessionID = id })
	if err != nil {
		t.Fatalf("open rw session: %v", err)
	}
	var roSessionID uint64
	err = backend.Open(context.Background(), 20, roEntry, func(id uint64) { roSessionID = id })
	if err != nil {
		t.Fatalf("open ro session: %v", err)
	}

	if status, _, err := backend.Forward(context.Background(), rwEntry.ConnectionID, rwSessionID, frameclass.Frame{Header: proto.Header{OpCode: proto.OpSessionResume}, Body: nil}); err != nil || status != proto.StatusOK {
		t.Fatalf("resume rw session: status=%d err=%v", status, err)
	}
	if status, _, err := backend.Forward(context.Background(), roEntry.ConnectionID, roSessionID, frameclass.Frame{Header: proto.Header{OpCode: proto.OpSessionResume}, Body: nil}); err != nil || status != proto.StatusOK {
		t.Fatalf("resume ro session: status=%d err=%v", status, err)
	}

	writeStatus, _, err := backend.Forward(context.Background(), rwEntry.ConnectionID, rwSessionID, frameclass.Frame{Header: proto.Header{OpCode: proto.OpWriteAt}, Body: append(proto.BuildReadWriteBody(8, 4), []byte("YUME")...)})
	if err != nil {
		t.Fatalf("rw write round trip: %v", err)
	}
	if writeStatus != proto.StatusOK {
		t.Fatalf("unexpected rw write status: %d", writeStatus)
	}

	readStatus, data, err := backend.Forward(context.Background(), roEntry.ConnectionID, roSessionID, frameclass.Frame{Header: proto.Header{OpCode: proto.OpReadAt}, Body: proto.BuildReadBody(8, 4)})
	if err != nil {
		t.Fatalf("ro read round trip: %v", err)
	}
	if readStatus != proto.StatusOK {
		t.Fatalf("unexpected ro read status: %d", readStatus)
	}
	if !bytes.Equal(data, proto.BuildReadResponseBody([]byte("YUME"))) {
		t.Fatalf("unexpected ro read payload: got=%v want=%v", data, proto.BuildReadResponseBody([]byte("YUME")))
	}

	roWriteStatus, _, err := backend.Forward(context.Background(), roEntry.ConnectionID, roSessionID, frameclass.Frame{Header: proto.Header{OpCode: proto.OpWriteAt}, Body: append(proto.BuildReadWriteBody(8, 4), []byte("FAIL")...)})
	if err != nil {
		t.Fatalf("ro write round trip: %v", err)
	}
	if roWriteStatus != proto.StatusIOReadOnly {
		t.Fatalf("expected ro write to be read only, got status %d", roWriteStatus)
	}
}

func TestLocalAdapterCloseSessionClosesSessionWithAnyValidReason(t *testing.T) {
	t.Parallel()

	rwExport, roExport := newGatewayTestExports(t)
	backend, err := NewLocalAdapter([]LocalExport{rwExport, roExport})
	if err != nil {
		t.Fatalf("NewLocalAdapter returned error: %v", err)
	}

	rwEntry, ok := backend.LookupRoute(rwExport.DiskID())
	if !ok {
		t.Fatal("expected rw route")
	}
	var rwSessionID uint64
	err = backend.Open(context.Background(), 10, rwEntry, func(id uint64) { rwSessionID = id })
	if err != nil {
		t.Fatalf("open rw session: %v", err)
	}

	closeBody := proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonProtocolError)
	if err := backend.CloseSession(rwEntry.ConnectionID, rwSessionID, closeBody); err != nil {
		t.Fatalf("send close notice: %v", err)
	}

	readStatus, _, err := backend.Forward(context.Background(), rwEntry.ConnectionID, rwSessionID, frameclass.Frame{Header: proto.Header{OpCode: proto.OpReadAt}, Body: proto.BuildReadBody(0, 1)})
	if err != nil {
		t.Fatalf("read after close notice: %v", err)
	}
	if readStatus != proto.StatusSessionUnavailable {
		t.Fatalf("expected closed session to be unavailable, got %d", readStatus)
	}
}

func TestLocalAdapterBridgesRODataChangedByRouteSession(t *testing.T) {
	t.Parallel()

	rwExport, roExport := newGatewayTestExports(t)
	backend, err := NewLocalAdapter([]LocalExport{rwExport, roExport})
	if err != nil {
		t.Fatalf("NewLocalAdapter returned error: %v", err)
	}

	roEntry, ok := backend.LookupRoute(roExport.DiskID())
	if !ok {
		t.Fatal("expected ro route")
	}
	var roSessionID uint64
	err = backend.Open(context.Background(), 20, roEntry, func(id uint64) { roSessionID = id })
	if err != nil {
		t.Fatalf("open ro session: %v", err)
	}

	handler := &recordingRouteSessionDataChangedHandler{}
	backend.SetDataChangedHandler(handler)
	backend.NotifySessionDataChanged(roSessionID)

	if handler.routeConnectionID != roEntry.ConnectionID {
		t.Fatalf("unexpected route connection id: got=%d want=%d", handler.routeConnectionID, roEntry.ConnectionID)
	}
	if handler.upstreamSessionID != roSessionID {
		t.Fatalf("unexpected upstream session id: got=%d want=%d", handler.upstreamSessionID, roSessionID)
	}
}

func newGatewayTestExports(t *testing.T) (*gatewayTestExport, *gatewayTestExport) {
	t.Helper()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	storage, err := storage.Open(rawPath, false, true)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	rwMetadata := session.Metadata{
		DiskID:        "DISK000000000001",
		DiskSizeBytes: 4096,
		ReadOnly:      false,
	}
	roMetadata := session.Metadata{
		DiskID:        "DISK000000000002",
		DiskSizeBytes: 4096,
		ReadOnly:      true,
	}
	return &gatewayTestExport{
			sessions: storersession.NewService(session.NewExclusiveManager(), storage, rwMetadata),
			metadata: rwMetadata,
		}, &gatewayTestExport{
			sessions: storersession.NewService(session.NewSharedManager(), storage, roMetadata),
			metadata: roMetadata,
		}
}

type gatewayTestExport struct {
	sessions *storersession.Service
	metadata session.Metadata
}

func (c *gatewayTestExport) DiskID() string {
	return c.metadata.DiskID
}

func (c *gatewayTestExport) ReadOnly() bool {
	return c.metadata.ReadOnly
}

func (c *gatewayTestExport) SessionService() *storersession.Service {
	return c.sessions
}

func (c *gatewayTestExport) RouteEntry(routeTarget string, connectionID uint64) route.Entry {
	return route.Entry{
		DiskID:       c.metadata.DiskID,
		RouteTarget:  routeTarget,
		ConnectionID: connectionID,
	}
}

type recordingRouteSessionDataChangedHandler struct {
	routeConnectionID uint64
	upstreamSessionID uint64
}

func (h *recordingRouteSessionDataChangedHandler) NotifyRouteSessionDataChanged(routeConnectionID uint64, upstreamSessionID uint64) {
	h.routeConnectionID = routeConnectionID
	h.upstreamSessionID = upstreamSessionID
}
