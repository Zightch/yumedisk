package gateway

import (
	"net"
	"strings"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

func TestPauseAckWaitsForAdmittedWrite(t *testing.T) {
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
	handler := newDataPlaneHandler(31, core.SessionService(), nil)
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
	}()

	sessionID := openResumedSession(t, clientConn)
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpWriteAt,
		3,
		sessionID,
		append(proto.BuildReadWriteBody(16, 4), []byte("YUME")...),
	)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-writeEntered:
	case <-time.After(time.Second):
		t.Fatal("write handler did not reach the commit hook")
	}

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionPause, 4, sessionID, nil)); err != nil {
		t.Fatalf("write pause request: %v", err)
	}
	buffer := make([]byte, frame.MaxPayloadSize)
	_ = clientConn.SetReadDeadline(time.Now().Add(150 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("pause acknowledged before the admitted write completed")
	}
	_ = clientConn.SetReadDeadline(time.Time{})

	close(releaseWrite)
	released = true

	pauseResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read pause response: %v", err)
	}
	if header := mustParseGatewayHeader(t, pauseResp); header.OpCode != proto.OpSessionPause || header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected pause response: %+v", header)
	}

	_ = clientConn.SetReadDeadline(time.Now().Add(150 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("write response was drained while the session was paused")
	}
	_ = clientConn.SetReadDeadline(time.Time{})

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionResume, 5, sessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
	seen := map[uint8]bool{}
	for index := 0; index < 2; index++ {
		resp, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read frame %d after resume: %v", index, err)
		}
		header := mustParseGatewayHeader(t, resp)
		if header.StatusCode != proto.StatusOK {
			t.Fatalf("unexpected frame %d after resume: %+v", index, header)
		}
		seen[header.OpCode] = true
	}
	if !seen[proto.OpSessionResume] || !seen[proto.OpWriteAt] {
		t.Fatalf("resume and held write response were not both delivered: %v", seen)
	}
}

func TestPauseDrainTimeoutRollsBackAndStopsConnection(t *testing.T) {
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
	handler := newDataPlaneHandler(32, core.SessionService(), nil)
	runtime := sessionio.NewRuntimeWithProfile(serverConn, handler, frameclass.StorerLinkProfile, 0)
	handler.setRuntime(runtime)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		close(releaseWrite)
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
	}()

	sessionID := openResumedSession(t, clientConn)
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpWriteAt,
		3,
		sessionID,
		append(proto.BuildReadWriteBody(16, 4), []byte("YUME")...),
	)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-writeEntered:
	case <-time.After(time.Second):
		t.Fatal("write handler did not reach the commit hook")
	}

	start := time.Now()
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionPause, 4, sessionID, nil)); err != nil {
		t.Fatalf("write pause request: %v", err)
	}

	select {
	case err := <-done:
		if err == nil || !strings.Contains(err.Error(), "pause drain timeout") {
			t.Fatalf("unexpected runtime error: %v", err)
		}
	case <-time.After(session.PauseDrainTimeout + 2*time.Second):
		t.Fatal("pause drain timeout did not stop the connection")
	}
	if elapsed := time.Since(start); elapsed < session.PauseDrainTimeout {
		t.Fatalf("pause ended after %s, before the %s drain timeout", elapsed, session.PauseDrainTimeout)
	}

	buffer := make([]byte, frame.MaxPayloadSize)
	_ = clientConn.SetReadDeadline(time.Now().Add(time.Second))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("pause was acknowledged despite the drain timeout")
	}
}

func openResumedSession(t *testing.T, conn net.Conn) uint64 {
	t.Helper()

	buffer := make([]byte, frame.MaxPayloadSize)
	if err := frame.WriteFrame(conn, buildGatewayRequest(proto.OpSessionOpen, 1, 0, nil)); err != nil {
		t.Fatalf("write open request: %v", err)
	}
	openResp, err := frame.ReadFrameInto(conn, buffer)
	if err != nil {
		t.Fatalf("read open response: %v", err)
	}
	openHeader := mustParseGatewayHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected open status: %d", openHeader.StatusCode)
	}

	if err := frame.WriteFrame(conn, buildGatewayRequest(proto.OpSessionResume, 2, openHeader.SessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
	resumeResp, err := frame.ReadFrameInto(conn, buffer)
	if err != nil {
		t.Fatalf("read resume response: %v", err)
	}
	if header := mustParseGatewayHeader(t, resumeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected resume status: %d", header.StatusCode)
	}
	return openHeader.SessionID
}
