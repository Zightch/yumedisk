package link

import (
	"bytes"
	"context"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"yumedisk/compact"
	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
	filestorage "yumedisk/server/internal/storage/file"
	storersession "yumedisk/server/internal/storer/session"
	"yumedisk/server/internal/testtls"
)

func TestDataPlaneHandlerOpenReadWriteAndClose(t *testing.T) {
	t.Parallel()

	core := newLinkTestCore(t)
	handler := newDataPlaneHandler(17, core.SessionService(), nil)

	openResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpSessionOpen, 1, 0, nil))
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	openHeader := mustParseGatewayHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected open status: %d", openHeader.StatusCode)
	}
	resumeResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpSessionResume, 10, openHeader.SessionID, nil))
	if err != nil {
		t.Fatalf("resume session: %v", err)
	}
	if header := mustParseGatewayHeader(t, resumeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected resume status: %d", header.StatusCode)
	}

	writePayload := append(proto.BuildReadWriteBody(4, 4), []byte("YUME")...)
	writeResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpWriteAt, 2, openHeader.SessionID, writePayload))
	if err != nil {
		t.Fatalf("write: %v", err)
	}
	if header := mustParseGatewayHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected write status: %d", header.StatusCode)
	}

	readResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpReadAt, 3, openHeader.SessionID, proto.BuildReadBody(4, 4)))
	if err != nil {
		t.Fatalf("read: %v", err)
	}
	readHeader := mustParseGatewayHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected read status: %d", readHeader.StatusCode)
	}
	if len(readResp) != proto.HeaderSize+1+4 || readResp[proto.HeaderSize] != proto.CompressRaw {
		t.Fatalf("unexpected read payload: %q", string(readResp[proto.HeaderSize:]))
	}
	if !bytes.Equal(readResp[proto.HeaderSize+1:], []byte("YUME")) {
		t.Fatalf("unexpected read payload: %q", string(readResp[proto.HeaderSize+1:]))
	}

	closeResp, err := handleLinkFrame(t, handler, buildGatewayNotice(
		proto.OpSessionCloseNotice,
		openHeader.SessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	))
	if err != nil {
		t.Fatalf("close notice: %v", err)
	}
	if closeResp != nil {
		t.Fatal("expected close notice to produce no response")
	}

	readAfterCloseResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpReadAt, 5, openHeader.SessionID, proto.BuildReadBody(4, 4)))
	if err != nil {
		t.Fatalf("read after close: %v", err)
	}
	if header := mustParseGatewayHeader(t, readAfterCloseResp); header.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("unexpected read-after-close status: %d", header.StatusCode)
	}
}

func TestDataPlaneHandlerRejectsBadOpenBodyAndAuthOps(t *testing.T) {
	t.Parallel()

	badOpen := buildGatewayRequest(proto.OpSessionOpen, 1, 0, []byte("unexpected"))
	classified, err := frameclass.ClassifyFrame(badOpen, frameclass.StorerLinkProfile)
	if err != nil {
		t.Fatalf("classify open with body: %v", err)
	}
	if classified.ResponseStatus != proto.StatusBadBody {
		t.Fatalf("unexpected open-with-body status: %d", classified.ResponseStatus)
	}

	authPayload := buildGatewayRequest(proto.OpAuthStart, 2, 0, []byte("DISK000000000001"))
	classified, err = frameclass.ClassifyFrame(authPayload, frameclass.StorerLinkProfile)
	if err != nil {
		t.Fatalf("classify auth start: %v", err)
	}
	if classified.ResponseStatus != proto.StatusUnsupportedOp {
		t.Fatalf("unexpected auth-op status: %d", classified.ResponseStatus)
	}
}

func TestDataPlaneHandlerAcceptsCompressedWriteAndReturnsCompressedRead(t *testing.T) {
	t.Parallel()

	core := newLinkTestCore(t)
	handler := newDataPlaneHandler(20, core.SessionService(), nil)

	openResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpSessionOpen, 1, 0, nil))
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	openHeader := mustParseGatewayHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected open status: %d", openHeader.StatusCode)
	}
	renegResp, err := handleLinkFrame(t, handler, buildGatewayRequest(
		proto.OpCompactRenegotiate, 10, openHeader.SessionID,
		proto.BuildCompactVersionsBody([]uint16{compact.VersionRaw, compact.VersionV1}),
	))
	if err != nil {
		t.Fatalf("renegotiate: %v", err)
	}
	renegHeader := mustParseGatewayHeader(t, renegResp)
	if renegHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected renegotiate status: %d", renegHeader.StatusCode)
	}
	selected, _, _, err := proto.ParseCompactRenegotiateResponseBody(renegResp[proto.HeaderSize:])
	if err != nil || selected != compact.VersionV1 {
		t.Fatalf("unexpected renegotiate body: selected=%d err=%v", selected, err)
	}
	resumeResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpSessionResume, 11, openHeader.SessionID, nil))
	if err != nil {
		t.Fatalf("resume session: %v", err)
	}
	if header := mustParseGatewayHeader(t, resumeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected resume status: %d", header.StatusCode)
	}

	data := bytes.Repeat([]byte("ABCDEFGH"), 256)
	writePayload := proto.BuildWriteRequestBody(128, data)
	if writePayload[12] != compact.CodecZstd1 {
		t.Fatalf("unexpected write compress code: got=%d want=%d", writePayload[12], compact.CodecZstd1)
	}
	writeResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpWriteAt, 2, openHeader.SessionID, writePayload))
	if err != nil {
		t.Fatalf("write: %v", err)
	}
	if header := mustParseGatewayHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected write status: %d", header.StatusCode)
	}

	readResp, err := handleLinkFrame(t, handler,
		buildGatewayRequest(proto.OpReadAt, 3, openHeader.SessionID, proto.BuildReadBody(128, uint32(len(data)))),
	)
	if err != nil {
		t.Fatalf("read: %v", err)
	}
	readHeader := mustParseGatewayHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected read status: %d", readHeader.StatusCode)
	}
	if readResp[proto.HeaderSize] != compact.CodecZstd1 {
		t.Fatalf("unexpected read compress code: got=%d want=%d", readResp[proto.HeaderSize], compact.CodecZstd1)
	}
	decoded, err := proto.ParseReadResponseBody(readResp[proto.HeaderSize:], uint32(len(data)))
	if err != nil {
		t.Fatalf("decode read payload: %v", err)
	}
	if !bytes.Equal(decoded, data) {
		t.Fatalf("unexpected decoded read payload")
	}
}

func TestDataPlaneHandlerReportsCompactMismatchAsWireStatus(t *testing.T) {
	t.Parallel()

	core := newLinkTestCore(t)
	handler := newDataPlaneHandler(22, core.SessionService(), nil)

	openResp, err := handleLinkFrame(t, handler, buildGatewayRequest(proto.OpSessionOpen, 1, 0, nil))
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	openHeader := mustParseGatewayHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected open status: %d", openHeader.StatusCode)
	}

	// The classifier would reject a version set without version 0 before the
	// handler runs. Call HandleFrame directly to pin the handler's own mapping
	// of the decode failure to the wire status.
	body := proto.BuildCompactVersionsBody([]uint16{compact.VersionV1})
	header := proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpCompactRenegotiate,
		RequestID:       10,
		SessionID:       openHeader.SessionID,
	}
	resp, err := handler.HandleFrame(frameclass.Frame{Header: header, Body: body})
	if err != nil {
		t.Fatalf("compact renegotiate: %v", err)
	}
	respHeader := mustParseGatewayHeader(t, resp)
	if respHeader.OpCode != proto.OpCompactRenegotiate || respHeader.RequestID != 10 {
		t.Fatalf("unexpected response header: %+v", respHeader)
	}
	if respHeader.SessionID != openHeader.SessionID {
		t.Fatalf("unexpected response session id: %d", respHeader.SessionID)
	}
	if respHeader.StatusCode != proto.StatusCompressionVersionMismatch {
		t.Fatalf("compact mismatch status = %#x, want %#x", respHeader.StatusCode, proto.StatusCompressionVersionMismatch)
	}
}

func TestLinkHeartbeatWatchdogTimesOutWithoutHeartbeat(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	watchdog := newLinkHeartbeatWatchdog(100 * time.Millisecond)
	watchdog.Mark()
	errCh := watchdog.Start(serverConn)
	defer watchdog.Stop()

	select {
	case err := <-errCh:
		if err != errLinkHeartbeatTimeout {
			t.Fatalf("unexpected watchdog error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("watchdog did not time out")
	}
}

func TestDataPlaneHandlerMarksWatchdogOnLinkHeartbeat(t *testing.T) {
	t.Parallel()

	core := newLinkTestCore(t)
	watchdog := newLinkHeartbeatWatchdog(time.Second)
	handler := newDataPlaneHandler(19, core.SessionService(), watchdog)

	resp, err := handleLinkFrame(t, handler, buildGatewayRequest(
		proto.OpLinkHeartbeat,
		1,
		0,
		proto.BuildLinkHeartbeatBody(9),
	))
	if err != nil {
		t.Fatalf("handle heartbeat: %v", err)
	}
	if header := mustParseGatewayHeader(t, resp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected heartbeat status: %d", header.StatusCode)
	}
	if !watchdog.Marked() {
		t.Fatal("expected watchdog mark to be updated")
	}
}

func TestLinkRuntimeHeartbeatIsNotStarvedByBlockedWriteCommitHook(t *testing.T) {
	t.Parallel()

	core := newLinkTestCore(t)
	writeEntered := make(chan struct{})
	releaseWrite := make(chan struct{})
	core.SessionService().SetWriteCommittedHook(func(session.Record) {
		close(writeEntered)
		<-releaseWrite
	})

	serverConn, clientConn := net.Pipe()
	runtime := sessionio.NewRuntimeWithProfile(serverConn, newDataPlaneHandler(21, core.SessionService(), nil), frameclass.StorerLinkProfile, 0)
	done := make(chan error, 1)
	released := false
	go func() {
		done <- runtime.Run()
	}()
	defer func() {
		if !released {
			close(releaseWrite)
		}
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
		<-done
	}()

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionOpen, 1, 0, nil)); err != nil {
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
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionResume, 4, openHeader.SessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
	resumeBuffer := make([]byte, frame.MaxPayloadSize)
	if _, err := frame.ReadFrameInto(clientConn, resumeBuffer); err != nil {
		t.Fatalf("read resume response: %v", err)
	}

	writeBody := proto.BuildReadWriteBody(16, 4)
	writeBody = append(writeBody, []byte("YUME")...)
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpWriteAt, 2, openHeader.SessionID, writeBody)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-writeEntered:
	case <-time.After(time.Second):
		t.Fatal("write handler did not reach the blocking commit hook")
	}

	if err := frame.WriteFrame(clientConn, buildGatewayRequest(
		proto.OpLinkHeartbeat,
		3,
		0,
		proto.BuildLinkHeartbeatBody(7),
	)); err != nil {
		t.Fatalf("write heartbeat request: %v", err)
	}
	if err := clientConn.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatalf("set heartbeat read deadline: %v", err)
	}
	heartbeatResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("heartbeat was starved by blocked write hook: %v", err)
	}
	heartbeatHeader := mustParseGatewayHeader(t, heartbeatResp)
	if heartbeatHeader.OpCode != proto.OpLinkHeartbeat || heartbeatHeader.RequestID != 3 || heartbeatHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected heartbeat response: %+v", heartbeatHeader)
	}
	_ = clientConn.SetReadDeadline(time.Time{})

	close(releaseWrite)
	released = true
	writeResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read write response after releasing hook: %v", err)
	}
	writeHeader := mustParseGatewayHeader(t, writeResp)
	if writeHeader.OpCode != proto.OpWriteAt || writeHeader.RequestID != 2 || writeHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected write response: %+v", writeHeader)
	}
}

func TestRegisterClientTimesOutWaitingForRegisterResponse(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	client := NewRegisterClient(RegisterInfo{
		GatewayToken: "gateway-token",
		DiskID:       "DISK000000000001",
		AuthVerifier: [64]byte{1},
	})

	done := make(chan error, 1)
	go func() {
		done <- client.Register(clientConn)
	}()

	buffer := make([]byte, frame.MaxPayloadSize)
	payload, err := frame.ReadFrameInto(serverConn, buffer)
	if err != nil {
		t.Fatalf("read register request: %v", err)
	}
	header := mustParseGatewayHeader(t, payload)
	if header.OpCode != proto.OpStorerRegister {
		t.Fatalf("unexpected register opcode: %d", header.OpCode)
	}

	select {
	case err := <-done:
		if err == nil {
			t.Fatal("expected register timeout error")
		}
		if !IsBootstrapFatal(err) {
			t.Fatalf("expected bootstrap fatal error, got: %v", err)
		}
		if !strings.Contains(err.Error(), "register response timeout") {
			t.Fatalf("unexpected error: %v", err)
		}
	case <-time.After(7 * time.Second):
		t.Fatal("register did not time out")
	}
}

func TestLinkRuntimeFailsBootstrapOnInvalidHelloResponse(t *testing.T) {
	t.Parallel()

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen invalid hello server: %v", err)
	}
	defer listener.Close()

	acceptDone := make(chan error, 1)
	go func() {
		conn, err := listener.Accept()
		if err != nil {
			acceptDone <- err
			return
		}
		defer conn.Close()

		_, err = conn.Write([]byte("BADHELLO"))
		acceptDone <- err
	}()

	runtime, err := NewLinkRuntime(
		listener.Addr().String(),
		RegisterInfo{
			GatewayToken: "gateway-token",
			DiskID:       "DISK000000000001",
			AuthVerifier: [64]byte{1},
		},
		newLinkTestCore(t).SessionService(),
		time.Second,
		false,
		nil,
	)
	if err != nil {
		t.Fatalf("new link runtime: %v", err)
	}

	err = runtime.Run(context.Background(), 7, nil)
	if err == nil {
		t.Fatal("expected bootstrap fatal error for invalid hello")
	}
	if !IsBootstrapFatal(err) {
		t.Fatalf("expected bootstrap fatal error, got: %v", err)
	}
	if !strings.Contains(err.Error(), "hello bootstrap failed") {
		t.Fatalf("unexpected error: %v", err)
	}
	if acceptErr := <-acceptDone; acceptErr != nil {
		t.Fatalf("accept invalid hello server: %v", acceptErr)
	}
}

/*
Renegotiation installs the selected version only after every data request

	admitted for the session has its response enqueued. A pre-pause write held
	in the commit hook keeps dataPending non-zero, so the renegotiate response
	must stay blocked until the write finishes.
*/
func TestCompactRenegotiateWaitsForSessionDataIdle(t *testing.T) {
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
	handler := newDataPlaneHandler(41, core.SessionService(), nil)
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
		5,
		sessionID,
		proto.BuildCompactVersionsBody([]uint16{compact.VersionRaw, compact.VersionV1}),
	)); err != nil {
		t.Fatalf("write renegotiate request: %v", err)
	}
	/* The admitted write still holds dataPending, so renegotiate must not
	   install or answer yet. */
	_ = clientConn.SetReadDeadline(time.Now().Add(100 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("renegotiate answered before the admitted write drained")
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	if version, err := core.SessionService().CompactVersion(sessionID); err != nil || version != compact.VersionRaw {
		t.Fatalf("version installed before data idle: version=%d err=%v", version, err)
	}

	close(releaseWrite)
	released = true
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	renegResp, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read renegotiate response: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Time{})
	renegHeader := mustParseGatewayHeader(t, renegResp)
	if renegHeader.OpCode != proto.OpCompactRenegotiate || renegHeader.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected renegotiate response: %+v", renegHeader)
	}
	selected, _, _, err := proto.ParseCompactRenegotiateResponseBody(renegResp[proto.HeaderSize:])
	if err != nil || selected != compact.VersionV1 {
		t.Fatalf("unexpected renegotiate body: selected=%d err=%v", selected, err)
	}
	if version, err := core.SessionService().CompactVersion(sessionID); err != nil || version != compact.VersionV1 {
		t.Fatalf("selected version not installed: version=%d err=%v", version, err)
	}

	/* The held write response is rewritten to raw and released by resume. */
	if err := frame.WriteFrame(clientConn, buildGatewayRequest(proto.OpSessionResume, 6, sessionID, nil)); err != nil {
		t.Fatalf("write resume request: %v", err)
	}
	_ = clientConn.SetReadDeadline(time.Now().Add(2 * time.Second))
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
	_ = clientConn.SetReadDeadline(time.Time{})
	if !seen[proto.OpSessionResume] || !seen[proto.OpWriteAt] {
		t.Fatalf("resume and held write response were not both delivered: %v", seen)
	}

	select {
	case err := <-done:
		t.Fatalf("connection stopped during renegotiate: %v", err)
	default:
	}
}

func newLinkTestTLSRuntime(t testing.TB) *bootstrap.ClientTLSRuntime {
	t.Helper()
	bundle, err := testtls.New()
	if err != nil {
		t.Fatal(err)
	}
	runtime, err := bootstrap.NewClientTLSRuntimeForTest(bundle.ClientConfig(false), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	return runtime
}

// handleLinkFrame runs the production classifier before the link handler, so
// tests exercise the same shape checks as the session runtime.
func handleLinkFrame(t *testing.T, handler *dataPlaneHandler, payload []byte) ([]byte, error) {
	t.Helper()
	classified, err := frameclass.ClassifyFrame(payload, frameclass.StorerLinkProfile)
	if err != nil {
		return nil, err
	}
	if classified.ResponseStatus != 0 {
		return proto.BuildErrorResponse(classified.Frame.Header, classified.ResponseStatus), nil
	}
	return handler.HandleFrame(classified.Frame)
}

func buildGatewayRequest(opCode uint8, requestID uint64, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

func buildGatewayNotice(opCode uint8, sessionID uint64, body []byte) []byte {
	return proto.BuildNotice(opCode, sessionID, body)
}

func mustParseGatewayHeader(t *testing.T, payload []byte) proto.Header {
	t.Helper()

	header, err := proto.ParseHeader(payload)
	if err != nil {
		t.Fatalf("parse header: %v", err)
	}
	return header
}

func newLinkTestCore(t *testing.T) *linkTestCore {
	t.Helper()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	storage, err := filestorage.Open(rawPath, false)
	if err != nil {
		t.Fatalf("open storage: %v", err)
	}
	t.Cleanup(func() { _ = storage.Close() })

	metadata := session.Metadata{
		DiskID:        "DISK000000000001",
		DiskSizeBytes: 4096,
		ReadOnly:      false,
	}
	return &linkTestCore{
		sessions: storersession.NewService(session.NewExclusiveManager(), storage, metadata),
		metadata: metadata,
	}
}

type linkTestCore struct {
	sessions *storersession.Service
	metadata session.Metadata
}

func (c *linkTestCore) DiskID() string {
	return c.metadata.DiskID
}

func (c *linkTestCore) SessionService() *storersession.Service {
	return c.sessions
}

func TestRewriteQueuedReadResponsesForVersionSwitch(t *testing.T) {
	t.Parallel()

	data := bytes.Repeat([]byte("ABCD"), 1024)
	body, err := proto.BuildReadResponseBodyForVersion(data, compact.VersionV1, proto.DefaultDataPlaneConfig(), 0)
	if err != nil {
		t.Fatalf("build compressed body: %v", err)
	}
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpReadAt,
		Flags:           proto.FlagResponse,
		RequestID:       1,
		SessionID:       9,
	}, payload)
	copy(payload[proto.HeaderSize:], body)

	rewritten := writer.RewriteReadResponseToRaw(payload, uint32(len(data)), compact.VersionV1)
	if rewritten == nil {
		t.Fatal("compressed response should be rewritten")
	}
	if rewritten[proto.HeaderSize] != proto.CompressRaw {
		t.Fatalf("rewritten code = %d", rewritten[proto.HeaderSize])
	}
	if !bytes.Equal(rewritten[proto.HeaderSize+proto.ReadResponseHeaderSize:], data) {
		t.Fatal("rewritten payload does not match raw data")
	}

	rawBody, err := proto.BuildReadResponseBodyForVersion(data, compact.VersionRaw, proto.DefaultDataPlaneConfig(), 0)
	if err != nil {
		t.Fatalf("build raw body: %v", err)
	}
	rawPayload := make([]byte, proto.HeaderSize+len(rawBody))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpReadAt,
		Flags:           proto.FlagResponse,
		RequestID:       2,
		SessionID:       9,
	}, rawPayload)
	copy(rawPayload[proto.HeaderSize:], rawBody)
	if writer.RewriteReadResponseToRaw(rawPayload, uint32(len(data)), compact.VersionRaw) != nil {
		t.Fatal("raw response should stay unchanged")
	}

	solid := bytes.Repeat([]byte{7}, 4096)
	solidBody, err := proto.BuildReadResponseBodyForVersion(solid, compact.VersionV1, proto.DefaultDataPlaneConfig(), 0)
	if err != nil {
		t.Fatalf("build solid body: %v", err)
	}
	solidPayload := make([]byte, proto.HeaderSize+len(solidBody))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpReadAt,
		Flags:           proto.FlagResponse,
		RequestID:       3,
		SessionID:       9,
	}, solidPayload)
	copy(solidPayload[proto.HeaderSize:], solidBody)
	if writer.RewriteReadResponseToRaw(solidPayload, uint32(len(solid)), compact.VersionV1) != nil {
		t.Fatal("solid response should stay unchanged")
	}
}
