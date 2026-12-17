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

func TestPauseDrainsAdmittedWrite(t *testing.T) {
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
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	_ = clientConn.SetReadDeadline(time.Now().Add(100 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("pause passed outstanding write")
	}
	close(releaseWrite)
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
		t.Fatalf("read pause response: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if header := mustParseGatewayHeader(t, pauseResp); header.OpCode != proto.OpSessionPause || header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected pause response: %+v", header)
	}

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionResume, 5, sessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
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
