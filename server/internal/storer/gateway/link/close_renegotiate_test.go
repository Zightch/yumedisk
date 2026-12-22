package link

import (
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

func TestCloseInterruptsPauseDrain(t *testing.T) {
	t.Parallel()

	core := newLinkTestCore(t)
	writeEntered := make(chan struct{})
	releaseWrite := make(chan struct{})
	var enteredOnce sync.Once
	core.SessionService().SetWriteCommittedHook(func(session.Record) {
		enteredOnce.Do(func() { close(writeEntered) })
		<-releaseWrite
	})

	serverConn, clientConn := net.Pipe()
	handler := newDataPlaneHandler(51, core.SessionService(), nil)
	runtime := sessionio.NewRuntimeWithProfile(serverConn, handler, frameclass.StorerLinkProfile, 0)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	released := false
	defer func() {
		if !released {
			close(releaseWrite)
		}
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
		select {
		case <-done:
		case <-time.After(2 * time.Second):
			t.Error("runtime did not stop after close-aware pause test")
		}
	}()

	sessionID := openResumedSession(t, clientConn)
	buffer := make([]byte, frame.MaxPayloadSize)

	// First write is stalled inside the commit hook and remains in flight.
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpWriteAt,
		3,
		sessionID,
		append(proto.BuildReadWriteBody(16, 4), []byte("YUME")...),
	)); err != nil {
		t.Fatalf("write first data request: %v", err)
	}
	select {
	case <-writeEntered:
	case <-time.After(time.Second):
		t.Fatal("first write did not reach the commit hook")
	}

	// Second write is admitted while the first write is active, so it stays in
	// the scheduler queue and only becomes a worker task after the first one
	// finishes. That is the not-yet-started data task that waits on the close
	// closing-session boundary once the close notice is read.
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpWriteAt,
		4,
		sessionID,
		append(proto.BuildReadWriteBody(20, 4), []byte("DONE")...),
	)); err != nil {
		t.Fatalf("write second data request: %v", err)
	}

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionPause, 5, sessionID, nil)); err != nil {
		t.Fatalf("write pause request: %v", err)
	}
	if err := frame.WriteFrame(clientConn, buildGatewayNotice(
		proto.OpSessionCloseNotice,
		sessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	)); err != nil {
		t.Fatalf("write close notice: %v", err)
	}

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpLinkHeartbeat,
		7,
		0,
		proto.BuildLinkHeartbeatBody(1),
	)); err != nil {
		t.Fatalf("write heartbeat request: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	heartbeatResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("lifecycle lane did not recover after close: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if header := mustParseGatewayHeader(t, heartbeatResp); header.OpCode != proto.OpLinkHeartbeat || header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected heartbeat response: %+v", header)
	}

	// Release the stalled write last: the queued task must drain rather than
	// stay blocked while the session is closing.
	close(releaseWrite)
	released = true
}
