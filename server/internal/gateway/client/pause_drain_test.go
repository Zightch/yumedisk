package client

import (
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	connectionpkg "yumedisk/server/internal/gateway/client/connection"
	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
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

func TestGatewayPauseDrainTimeoutReturnsSessionActiveAndKeepsConnection(t *testing.T) {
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
	_ = clientConn.SetReadDeadline(time.Now().Add(serversession.PauseDrainTimeout + 2*time.Second))
	pauseResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("connection did not survive the pause drain timeout: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if elapsed := time.Since(start); elapsed < serversession.PauseDrainTimeout {
		t.Fatalf("pause ended after %s, before the %s drain timeout", elapsed, serversession.PauseDrainTimeout)
	}
	pauseHeader := mustParseGatewayHeader(t, pauseResp)
	if pauseHeader.OpCode != proto.OpSessionPause || pauseHeader.RequestID != 3 {
		t.Fatalf("unexpected pause response: %+v", pauseHeader)
	}
	if pauseHeader.StatusCode != proto.StatusSessionActive {
		t.Fatalf("pause drain timeout returned %#x, want StatusSessionActive", pauseHeader.StatusCode)
	}

	select {
	case err := <-done:
		t.Fatalf("connection stopped after a session-scoped pause timeout: %v", err)
	default:
	}

	// The blocked write still belongs to the same session; releasing it must
	// deliver its response on the same connection, proving the timeout did not
	// tear down the session or the transport.
	close(backend.releaseWrite)
	released = true
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	writeResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read held write response after the pause timeout: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if header := mustParseGatewayHeader(t, writeResp); header.OpCode != proto.OpWriteAt || header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected held write response: %+v", header)
	}

	// The rejected pause was rolled back: retrying it drains immediately.
	if err := frame.WriteFrame(clientConn, buildRequest(proto.OpSessionPause, 4, sessionID, nil)); err != nil {
		t.Fatalf("write pause retry: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	retryResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read pause retry response: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if header := mustParseGatewayHeader(t, retryResp); header.OpCode != proto.OpSessionPause || header.StatusCode != proto.StatusOK {
		t.Fatalf("pause retry was not accepted after the rollback: %+v", header)
	}
}
