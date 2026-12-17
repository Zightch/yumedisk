package client

import (
	"context"
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/frame"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

// stagedEnqueueBackend models the asynchronous storer proxy: the data request
// is admitted, then the test decides when it reaches the next-hop writer, and
// the request stays in flight after the enqueue signal.
type stagedEnqueueBackend struct {
	*scopeTestBackend

	writeEntered   chan struct{}
	allowEnqueue   chan struct{}
	releaseWrite   chan struct{}
	writeCompleted chan struct{}
	writeOnce      sync.Once
	completedOnce  sync.Once

	mu            sync.Mutex
	upstreamOrder []uint8
}

func (b *stagedEnqueueBackend) RoundTripContext(
	ctx context.Context,
	routeConnectionID uint64,
	sessionID uint64,
	opCode uint8,
	body []byte,
	gbps float64,
) (uint16, []byte, error) {
	b.mu.Lock()
	b.upstreamOrder = append(b.upstreamOrder, opCode)
	b.mu.Unlock()

	switch opCode {
	case proto.OpSessionPause, proto.OpSessionResume:
		return proto.StatusOK, nil, nil
	case proto.OpWriteAt:
		b.writeOnce.Do(func() { close(b.writeEntered) })
		<-b.allowEnqueue
		routeapi.NotifyRequestEnqueued(ctx)
		<-b.releaseWrite
		status, responseBody, err := b.scopeTestBackend.RoundTrip(routeConnectionID, sessionID, opCode, body)
		b.completedOnce.Do(func() { close(b.writeCompleted) })
		return status, responseBody, err
	default:
		return b.scopeTestBackend.RoundTrip(routeConnectionID, sessionID, opCode, body)
	}
}

func (b *stagedEnqueueBackend) order() []uint8 {
	b.mu.Lock()
	defer b.mu.Unlock()
	return append([]uint8(nil), b.upstreamOrder...)
}

/*
A production connection is built by ServeAcceptedConnection, which used to
create &State{ID} directly without calling NewConnectionState; the handler's
barrier map therefore stayed empty and SessionPause never waited. This test
enters through the same production transport and hook builder, and proves pause
is only forwarded after the admitted write reaches the storer writer.
*/
func TestGatewayProductionConnectionPauseWaitsForEnqueue(t *testing.T) {
	t.Parallel()

	backend := &stagedEnqueueBackend{
		scopeTestBackend: newScopeTestBackend(t),
		writeEntered:     make(chan struct{}),
		allowEnqueue:     make(chan struct{}),
		releaseWrite:     make(chan struct{}),
		writeCompleted:   make(chan struct{}),
	}
	handler, err := NewHandler(backend, backend, NewNoticeRuntime("test"))
	if err != nil {
		t.Fatalf("new handler: %v", err)
	}

	serverConn, clientConn := net.Pipe()
	ctx, cancel := context.WithCancel(context.Background())
	const connectionID = uint64(scopeTestPendingConnIDRW)

	var boundState *connectionpkg.State
	runtimeReady := make(chan struct{})
	serveDone := make(chan struct{})
	go func() {
		defer close(serveDone)
		connectionpkg.ServeAcceptedConnection(ctx, serverConn, handler, connectionID, NewClientConnectionHooks(
			"test",
			nil,
			func(runtime *sessionio.Runtime, state *connectionpkg.State) {
				boundState = state
				handler.BindRuntime(state.ID, runtime)
				close(runtimeReady)
			},
			func(state *connectionpkg.State) {
				handler.UnbindRuntime(state.ID)
			},
		))
	}()
	enqueued := false
	released := false
	defer func() {
		if !enqueued {
			close(backend.allowEnqueue)
		}
		if !released {
			close(backend.releaseWrite)
		}
		_ = clientConn.Close()
		cancel()
		select {
		case <-serveDone:
		case <-time.After(2 * time.Second):
			t.Error("production connection did not stop")
		}
	}()

	if _, err := bootstrap.ConnectClient(clientConn); err != nil {
		t.Fatalf("hello bootstrap: %v", err)
	}
	select {
	case <-runtimeReady:
	case <-time.After(time.Second):
		t.Fatal("production connection runtime was not bound")
	}
	if boundState == nil || boundState.ConnectionID() != connectionID {
		t.Fatalf("production connection state not initialized: %+v", boundState)
	}
	if handler.barrierFor(connectionID) == nil {
		t.Fatal("production connection has no enqueue barrier after BindRuntime")
	}

	authID := handler.grants.Issue(connectionID, scopeTestRWDiskID, time.Now().Add(time.Minute))
	if err := frame.WriteFrame(clientConn, buildRequest(
		proto.OpSessionOpen,
		1,
		0,
		proto.BuildSessionOpenRequestBody(authID),
	)); err != nil {
		t.Fatalf("write open request: %v", err)
	}
	buffer := make([]byte, frame.MaxPayloadSize)
	openResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read open response: %v", err)
	}
	openHeader := mustParseGatewayHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected open status: %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionResume, 10, sessionID, nil)); err != nil {
		t.Fatal(err)
	}
	ack, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil || mustParseGatewayHeader(t, ack).StatusCode != proto.StatusOK {
		t.Fatalf("initial resume: %v", err)
	}
	backend.mu.Lock()
	backend.upstreamOrder = nil
	backend.mu.Unlock()

	writeBody := append(proto.BuildReadWriteBody(0, 4), []byte("YUME")...)
	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpWriteAt, 2, sessionID, writeBody)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-backend.writeEntered:
	case <-time.After(time.Second):
		t.Fatal("admitted write did not reach the storer proxy")
	}

	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionPause, 3, sessionID, nil)); err != nil {
		t.Fatalf("write pause request: %v", err)
	}
	// The write is admitted but has not reached the storer writer. Pause must
	// neither answer nor reach the proxy until the enqueue signal fires.
	_ = clientConn.SetReadDeadline(time.Now().Add(100 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("pause acknowledged before the admitted write was enqueued")
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if order := backend.order(); len(order) != 1 || order[0] != proto.OpWriteAt {
		t.Fatalf("pause reached the proxy before the admitted write: %v", order)
	}

	close(backend.allowEnqueue)
	enqueued = true
	_ = clientConn.SetReadDeadline(time.Now().Add(100 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("pause overtook downstream write")
	}
	if order := backend.order(); len(order) != 2 || order[1] != proto.OpSessionPause {
		t.Fatalf("expected pause forwarded before completion: %v", order)
	}
	close(backend.releaseWrite)
	released = true
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	writeResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatal(err)
	}
	if h := mustParseGatewayHeader(t, writeResp); h.OpCode != proto.OpWriteAt || h.StatusCode != proto.StatusOK {
		t.Fatalf("expected write before pause: %+v", h)
	}
	pauseResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read pause response after enqueue: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	pauseHeader := mustParseGatewayHeader(t, pauseResp)
	if pauseHeader.OpCode != proto.OpSessionPause || pauseHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected pause response: %+v", pauseHeader)
	}
	if order := backend.order(); len(order) != 2 || order[0] != proto.OpWriteAt || order[1] != proto.OpSessionPause {
		t.Fatalf("pause was not forwarded after the admitted write was enqueued: %v", order)
	}

}

func TestBindRuntimeCreatesBarrierAndUnbindIsIdempotent(t *testing.T) {
	t.Parallel()

	backend := newScopeTestBackend(t)
	handler, err := NewHandler(backend, backend, NewNoticeRuntime("test"))
	if err != nil {
		t.Fatalf("new handler: %v", err)
	}
	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()
	runtime := sessionio.NewRuntimeWithProfile(serverConn, &stubFrameHandler{}, frameclass.ClientFacingProfile, 0)
	defer runtime.Close()

	handler.BindRuntime(7, runtime)
	first := handler.barrierFor(7)
	if first == nil {
		t.Fatal("BindRuntime did not create a connection barrier")
	}
	handler.BindRuntime(7, runtime)
	if second := handler.barrierFor(7); second != first {
		t.Fatal("repeated BindRuntime replaced the connection barrier")
	}

	handler.UnbindRuntime(7)
	handler.UnbindRuntime(7)
	if barrier := handler.barrierFor(7); barrier != nil {
		t.Fatal("UnbindRuntime left the connection barrier behind")
	}
}

type stubFrameHandler struct{}

func (*stubFrameHandler) HandleFrame(frameclass.Frame) ([]byte, error) { return nil, nil }
