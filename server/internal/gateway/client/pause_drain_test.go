package client

import (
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

// blockingWriteBackend holds one WriteAt inside the storer proxy so the
// gateway-side pause drain has an admitted data task to wait for.
type blockingWriteBackend struct {
	*scopeTestBackend

	writeEntered chan struct{}
	releaseWrite chan struct{}
	writeOnce    sync.Once
}

func (b *blockingWriteBackend) RoundTrip(routeConnectionID uint64, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	switch opCode {
	case proto.OpSessionPause, proto.OpSessionResume:
		return proto.StatusOK, nil, nil
	case proto.OpWriteAt:
		b.writeOnce.Do(func() { close(b.writeEntered) })
		<-b.releaseWrite
	}
	return b.scopeTestBackend.RoundTrip(routeConnectionID, sessionID, opCode, body)
}

/* 暂停不再等调度器排空：pause ack 必须立刻返回，预暂停已准入的写继续执行，
   它的 ack 可以被 writer gate 扣到 resume 之后。 */
func TestGatewayPauseAcknowledgesWithoutWaitingForAdmittedWrite(t *testing.T) {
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

	writeBody := append(proto.BuildReadWriteBody(0, 4), []byte("YUME")...)
	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpWriteAt, 2, sessionID, writeBody)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-backend.writeEntered:
	case <-time.After(time.Second):
		t.Fatal("write did not reach the storer proxy")
	}

	start := time.Now()
	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionPause, 3, sessionID, nil)); err != nil {
		t.Fatalf("write pause request: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	pauseResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read pause response: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if elapsed := time.Since(start); elapsed > time.Second {
		t.Fatalf("pause waited %s for the admitted write; it must not drain", elapsed)
	}
	pauseHeader := mustParseGatewayHeader(t, pauseResp)
	if pauseHeader.OpCode != proto.OpSessionPause || pauseHeader.RequestID != 3 {
		t.Fatalf("unexpected pause response: %+v", pauseHeader)
	}
	if pauseHeader.StatusCode != proto.StatusOK {
		t.Fatalf("pause returned %#x, want StatusOK", pauseHeader.StatusCode)
	}

	/* 预暂停的写继续执行；它的 ack 属于被暂停的会话，由 writer gate 扣住。 */
	close(backend.releaseWrite)
	released = true
	_ = clientConn.SetReadDeadline(time.Now().Add(200 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("write response arrived while the session was paused")
	}
	_ = clientConn.SetReadDeadline(time.Time{})

	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionResume, 4, sessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	seen := make(map[uint8]bool)
	for len(seen) < 2 {
		resp, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read post-resume responses: %v (seen=%v)", err, seen)
		}
		header := mustParseGatewayHeader(t, resp)
		if header.StatusCode != proto.StatusOK {
			t.Fatalf("unexpected status after resume: %+v", header)
		}
		seen[header.OpCode] = true
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if !seen[proto.OpSessionResume] || !seen[proto.OpWriteAt] {
		t.Fatalf("resume and held write response were not both delivered: %v", seen)
	}

	select {
	case err := <-done:
		t.Fatalf("connection stopped during pause/resume: %v", err)
	default:
	}
}
