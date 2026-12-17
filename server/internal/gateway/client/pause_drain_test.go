package client

import (
	"context"
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

// blockingWriteBackend holds one WriteAt inside the storer proxy until the
// test releases it, and records the order in which the gateway forwards
// requests upstream.
type blockingWriteBackend struct {
	*scopeTestBackend

	writeEntered chan struct{}
	releaseWrite chan struct{}
	writeOnce    sync.Once

	mu            sync.Mutex
	upstreamOrder []uint8
}

func (b *blockingWriteBackend) RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	b.mu.Lock()
	b.upstreamOrder = append(b.upstreamOrder, opCode)
	b.mu.Unlock()

	switch opCode {
	case proto.OpSessionPause, proto.OpSessionResume:
		return proto.StatusOK, nil, nil
	case proto.OpWriteAt:
		b.writeOnce.Do(func() { close(b.writeEntered) })
		<-b.releaseWrite
	}
	return b.scopeTestBackend.RoundTrip(routeConnectionID, sessionID, opCode, body)
}

func (b *blockingWriteBackend) order() []uint8 {
	b.mu.Lock()
	defer b.mu.Unlock()
	return append([]uint8(nil), b.upstreamOrder...)
}

/*
Pause now waits for every pre-pause data request admitted at the

	client-facing read loop to be handed to the storer proxy before it forwards
	the pause upstream. It still does not wait for the request to complete.
*/
func TestGatewayPauseWaitsForAdmittedWriteEnqueue(t *testing.T) {
	t.Parallel()

	backend := &blockingWriteBackend{
		scopeTestBackend: newScopeTestBackend(t),
		writeEntered:     make(chan struct{}),
		releaseWrite:     make(chan struct{}),
	}
	handler, err := NewHandler(backend, backend, NewNoticeRuntime("test"))
	if err != nil {
		t.Fatalf("new handler: %v", err)
	}

	serverConn, clientConn := net.Pipe()
	state := handler.NewConnectionState(scopeTestPendingConnIDRW)
	runtime := sessionio.NewRuntimeWithProfile(
		serverConn,
		connectionpkg.NewHandler(handler, state),
		frameclass.ClientFacingProfile,
		0,
	)
	handler.BindRuntime(state.ConnectionID(), runtime)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	released := false
	defer func() {
		if !released {
			close(backend.releaseWrite)
		}
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
	}()

	authID := handler.grants.Issue(state.ConnectionID(), scopeTestRWDiskID, time.Now().Add(time.Minute))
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
		t.Fatal("write did not reach the storer proxy")
	}

	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionPause, 3, sessionID, nil)); err != nil {
		t.Fatalf("write pause request: %v", err)
	}
	/* The admitted write has not reached the writer yet, so pause must still be
	   held. No response may arrive and pause must not reach the proxy. */
	_ = clientConn.SetReadDeadline(time.Now().Add(50 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("pause acknowledged before the admitted write was enqueued")
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if order := backend.order(); len(order) != 1 || order[0] != proto.OpWriteAt {
		t.Fatalf("pause reached the proxy before the admitted write: %v", order)
	}

	close(backend.releaseWrite)
	released = true
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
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
		t.Fatalf("read pause response: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	pauseHeader := mustParseGatewayHeader(t, pauseResp)
	if pauseHeader.OpCode != proto.OpSessionPause || pauseHeader.RequestID != 3 {
		t.Fatalf("unexpected pause response: %+v", pauseHeader)
	}
	if pauseHeader.StatusCode != proto.StatusOK {
		t.Fatalf("pause returned %#x, want StatusOK", pauseHeader.StatusCode)
	}
	if order := backend.order(); len(order) != 2 || order[0] != proto.OpWriteAt || order[1] != proto.OpSessionPause {
		t.Fatalf("pause was not forwarded after the admitted write: %v", order)
	}

	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionResume, 4, sessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	resp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatal(err)
	}
	if h := mustParseGatewayHeader(t, resp); h.OpCode != proto.OpSessionResume || h.StatusCode != proto.StatusOK {
		t.Fatalf("expected ResumeAck: %+v", h)
	}
	select {
	case err := <-done:
		t.Fatalf("connection stopped during pause/resume: %v", err)
	default:
	}
}

func TestEnqueueBarrierWaitTimesOutWithContext(t *testing.T) {
	t.Parallel()

	barrier := newEnqueueBarrier()
	barrier.Admit(9)
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer cancel()
	if barrier.Wait(ctx, 9) {
		t.Fatal("barrier reported idle while a request was still pending")
	}
	barrier.complete(9)
	if !barrier.Wait(context.Background(), 9) {
		t.Fatal("barrier did not report idle after the request completed")
	}
}
