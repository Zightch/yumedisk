package link

import (
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/compact"
	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

/*
Renegotiate runs on the lifecycle lane and used to wait for dataPending to
reach zero. A session close notice is queued on the same lane, and data tasks
that have not started yet block on the close barrier, so the wait could never
finish: the lane could not process the close that would release the tasks. The
close-aware wait must return false instead, so renegotiate answers
StatusSessionUnavailable without installing a version, and the lane can then
process the close.
*/
func TestCompactRenegotiateReleasesLifecycleOnSessionClose(t *testing.T) {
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
	handler.setRuntime(runtime)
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
			t.Error("runtime did not stop after close-aware renegotiate test")
		}
	}()

	sessionID := openResumedSession(t, clientConn)
	buffer := make([]byte, frame.MaxPayloadSize)

	// First write is stalled inside the commit hook and holds dataPending.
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
	// barrier once the close notice is read.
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
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	pauseResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read pause response: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if header := mustParseGatewayHeader(t, pauseResp); header.OpCode != proto.OpSessionPause || header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected pause response: %+v", header)
	}

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpCompactRenegotiate,
		6,
		sessionID,
		proto.BuildCompactVersionsBody([]uint16{compact.VersionRaw, compact.VersionV1}),
	)); err != nil {
		t.Fatalf("write renegotiate request: %v", err)
	}
	// The close notice is read while the renegotiate waits on the lifecycle
	// lane. Without a close-aware wait the two would deadlock.
	if err := frame.WriteFrame(clientConn, buildGatewayNotice(
		proto.OpSessionCloseNotice,
		sessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	)); err != nil {
		t.Fatalf("write close notice: %v", err)
	}

	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	renegResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("renegotiate deadlocked behind session close: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	renegHeader := mustParseGatewayHeader(t, renegResp)
	if renegHeader.OpCode != proto.OpCompactRenegotiate || renegHeader.RequestID != 6 {
		t.Fatalf("unexpected renegotiate response: %+v", renegHeader)
	}
	if renegHeader.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("renegotiate status = %#x, want StatusSessionUnavailable", renegHeader.StatusCode)
	}
	if version, err := core.SessionService().CompactVersion(sessionID); err == nil && version != compact.VersionRaw {
		t.Fatalf("renegotiate installed version %d after close started", version)
	}

	// The lifecycle lane must still answer connection-level control frames
	// after the close. Send this before releasing the stalled write so no data
	// response can race the heartbeat response on the client side.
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
	// stay blocked on the close barrier.
	close(releaseWrite)
	released = true
}
