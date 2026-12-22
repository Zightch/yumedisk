package connection

import (
	"bytes"
	"context"
	"errors"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

func TestServeAcceptedConnectionUsesProtocolErrorCloseReason(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()

	parent := &recordingParent{handleErr: ErrProtocolViolation}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	done := make(chan struct{})
	go func() {
		ServeAcceptedConnection(ctx, serverConn, parent, 7, Hooks{LogPrefix: "test"})
		close(done)
	}()

	if _, err := bootstrap.ConnectClient(clientConn); err != nil {
		t.Fatalf("hello bootstrap: %v", err)
	}
	if err := frame.WriteFrame(clientConn, []byte{1}); err != nil {
		t.Fatalf("write test payload: %v", err)
	}

	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("connection runtime did not stop in time")
	}
	if got := parent.closeReason(); got != proto.SessionCloseReasonProtocolError {
		t.Fatalf("unexpected close reason: %d", got)
	}
}

func TestServeAcceptedConnectionUsesGatewayShutdownReasonOnContextCancel(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()

	parent := &recordingParent{}
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		ServeAcceptedConnection(ctx, serverConn, parent, 8, Hooks{LogPrefix: "test"})
		close(done)
	}()

	if _, err := bootstrap.ConnectClient(clientConn); err != nil {
		t.Fatalf("hello bootstrap: %v", err)
	}
	cancel()

	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("connection runtime did not stop in time")
	}
	if got := parent.closeReason(); got != proto.SessionCloseReasonGatewayShutdown {
		t.Fatalf("unexpected close reason: %d", got)
	}
}

func TestServeAcceptedConnectionClosesLifecycleStateOnShutdown(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()

	parent := &recordingParent{}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	stateReady := make(chan struct{})
	var acceptedState *State
	done := make(chan struct{})
	go func() {
		ServeAcceptedConnection(ctx, serverConn, parent, 10, Hooks{
			LogPrefix: "test",
			OnConnected: func(_ net.Conn, state *State) {
				acceptedState = state
				if err := state.BeginAuth(); err != nil {
					panic(err)
				}
				close(stateReady)
			},
		})
		close(done)
	}()

	if _, err := bootstrap.ConnectClient(clientConn); err != nil {
		t.Fatalf("hello bootstrap: %v", err)
	}
	select {
	case <-stateReady:
	case <-time.After(time.Second):
		t.Fatal("connection state was not initialized")
	}
	cancel()

	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("accepted connection did not stop")
	}
	if acceptedState == nil {
		t.Fatal("missing accepted connection state")
	}
	if acceptedState.PendingAuth() {
		t.Fatal("connection shutdown left auth in flight")
	}
	if err := acceptedState.BeginSessionOpen(); err == nil {
		t.Fatal("connection shutdown state accepted a new session open")
	}
}

func TestServeAcceptedConnectionReadsHeartbeatWhileDataHandlerIsBlocked(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	parent := &blockingConnectionParent{
		dataStarted:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
		releaseData:   make(chan struct{}),
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	defer clientConn.Close()

	done := make(chan struct{})
	go func() {
		ServeAcceptedConnection(ctx, serverConn, parent, 9, Hooks{LogPrefix: "test"})
		close(done)
	}()

	if _, err := bootstrap.ConnectClient(clientConn); err != nil {
		t.Fatalf("hello bootstrap: %v", err)
	}
	openConnectionSession(t, clientConn)
	if err := frame.WriteFrame(clientConn, connectionPayload(proto.OpReadAt, 1, 7)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-parent.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}

	if err := frame.WriteFrame(clientConn, connectionPayload(proto.OpConnHeartbeat, 2, 0)); err != nil {
		t.Fatalf("write heartbeat request: %v", err)
	}
	select {
	case <-parent.heartbeatSeen:
	case <-time.After(time.Second):
		t.Fatal("heartbeat handler was starved behind a blocked data handler")
	}

	parent.release()
	buffer := make([]byte, frame.MaxPayloadSize)
	seenHeartbeatResponse := false
	for index := 0; index < 2; index++ {
		response, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read response %d: %v", index, err)
		}
		header, err := proto.ParseHeader(response)
		if err != nil {
			t.Fatalf("parse response %d: %v", index, err)
		}
		if header.OpCode == proto.OpConnHeartbeat && header.Flags == proto.FlagResponse {
			seenHeartbeatResponse = true
		}
	}
	if !seenHeartbeatResponse {
		t.Fatal("heartbeat response was not produced")
	}

	cancel()
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("accepted connection did not stop")
	}
}

func TestServeAcceptedConnectionKeepsWatchdogAliveUnderThreeMbpsLoad(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()
	limitedConn := &connectionRateLimitedConn{Conn: serverConn, bytesPerSecond: 375_000}
	parent := &bandwidthConnectionParent{heartbeatSeen: make(chan struct{})}
	watchdog := newTestConnectionWatchdog(3 * time.Second)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	done := make(chan struct{})
	go func() {
		ServeAcceptedConnection(ctx, limitedConn, parent, 11, Hooks{
			LogPrefix: "test",
			WatchdogFactory: func() Watchdog {
				return watchdog
			},
		})
		close(done)
	}()

	if _, err := bootstrap.ConnectClient(clientConn); err != nil {
		t.Fatalf("hello bootstrap: %v", err)
	}
	openConnectionSession(t, clientConn)
	const dataRequestCount = 6
	const heartbeatRequestCount = 3
	for index := 0; index < dataRequestCount; index++ {
		if err := frame.WriteFrame(clientConn, connectionPayload(proto.OpReadAt, uint64(index+1), 7)); err != nil {
			t.Fatalf("write data request %d: %v", index, err)
		}
		if (index+1)%2 == 0 {
			if err := frame.WriteFrame(clientConn, connectionPayload(proto.OpConnHeartbeat, uint64(dataRequestCount+index/2+1), 0)); err != nil {
				t.Fatalf("write heartbeat request %d: %v", index/2, err)
			}
		}
	}
	select {
	case <-parent.heartbeatSeen:
	case <-time.After(time.Second):
		t.Fatal("heartbeat handler did not run under sustained load")
	}

	buffer := make([]byte, frame.MaxPayloadSize)
	dataResponses := 0
	heartbeatResponses := 0
	for index := 0; index < dataRequestCount+heartbeatRequestCount; index++ {
		response, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read response %d under watchdog load: %v", index, err)
		}
		header, err := proto.ParseHeader(response)
		if err != nil {
			t.Fatalf("parse response %d: %v", index, err)
		}
		switch header.OpCode {
		case proto.OpReadAt:
			dataResponses++
			if len(response) != frame.MaxPayloadSize {
				t.Fatalf("unexpected data response size: %d", len(response))
			}
		case proto.OpConnHeartbeat:
			heartbeatResponses++
		default:
			t.Fatalf("unexpected response opcode under watchdog load: %d", header.OpCode)
		}
	}
	if dataResponses != dataRequestCount || heartbeatResponses != heartbeatRequestCount {
		t.Fatalf("unexpected response counts under watchdog load: data=%d heartbeat=%d", dataResponses, heartbeatResponses)
	}
	if watchdog.timedOut.Load() {
		t.Fatal("watchdog timed out during sustained load")
	}

	cancel()
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("accepted connection did not stop after watchdog load")
	}
}

type recordingParent struct {
	handleErr error
	reasonCh  chan uint16
}

type blockingConnectionParent struct {
	dataStarted   chan struct{}
	heartbeatSeen chan struct{}
	releaseData   chan struct{}
	dataOnce      sync.Once
	heartbeatOnce sync.Once
	releaseOnce   sync.Once
}

type bandwidthConnectionParent struct {
	heartbeatSeen chan struct{}
	heartbeatOnce sync.Once
	heartbeats    atomic.Int32
}

func (p *bandwidthConnectionParent) HandleFrame(_ context.Context, state *State, in frameclass.Frame) ([]byte, error) {
	header := in.Header
	switch header.OpCode {
	case proto.OpSessionOpen:
		return proto.BuildResponseWithSessionID(header, proto.StatusOK, 7, nil), nil
	case proto.OpSessionResume:
		return proto.BuildSuccessResponse(header, nil), nil
	case proto.OpReadAt:
		return proto.BuildResponseWithSessionID(
			header,
			proto.StatusOK,
			header.SessionID,
			bytes.Repeat([]byte{0xA5}, frame.MaxPayloadSize-proto.HeaderSize),
		), nil
	case proto.OpConnHeartbeat:
		state.MarkHeartbeat()
		p.heartbeats.Add(1)
		p.heartbeatOnce.Do(func() { close(p.heartbeatSeen) })
		return proto.BuildSuccessResponse(header, nil), nil
	default:
		return nil, errors.New("unexpected bandwidth watchdog opcode")
	}
}

func (p *bandwidthConnectionParent) CloseConnectionWithReason(uint64, uint16) {}

type connectionRateLimitedConn struct {
	net.Conn
	bytesPerSecond int64
}

func (c *connectionRateLimitedConn) Write(payload []byte) (int, error) {
	delay := time.Duration((int64(len(payload)) * int64(time.Second)) / c.bytesPerSecond)
	if delay > 0 {
		time.Sleep(delay)
	}
	return c.Conn.Write(payload)
}

type testConnectionWatchdog struct {
	timeout  time.Duration
	deadline atomic.Int64
	stop     chan struct{}
	stopOnce sync.Once
	timedOut atomic.Bool
	errCh    chan error
}

func newTestConnectionWatchdog(timeout time.Duration) *testConnectionWatchdog {
	return &testConnectionWatchdog{
		timeout: timeout,
		stop:    make(chan struct{}),
		errCh:   make(chan error, 1),
	}
}

func (w *testConnectionWatchdog) Mark() {
	w.deadline.Store(time.Now().Add(w.timeout).UnixNano())
}

func (w *testConnectionWatchdog) Start(conn net.Conn) <-chan error {
	go func() {
		ticker := time.NewTicker(w.timeout / 3)
		defer ticker.Stop()
		for {
			select {
			case <-ticker.C:
				if deadline := w.deadline.Load(); deadline != 0 && time.Now().UnixNano() >= deadline {
					w.timedOut.Store(true)
					_ = conn.Close()
					w.errCh <- errors.New("test watchdog timeout")
					return
				}
			case <-w.stop:
				return
			}
		}
	}()
	return w.errCh
}

func (w *testConnectionWatchdog) Stop() {
	w.stopOnce.Do(func() { close(w.stop) })
}

func (p *blockingConnectionParent) HandleFrame(_ context.Context, _ *State, in frameclass.Frame) ([]byte, error) {
	header := in.Header
	switch header.OpCode {
	case proto.OpSessionOpen:
		return proto.BuildResponseWithSessionID(header, proto.StatusOK, 7, nil), nil
	case proto.OpSessionResume:
		return proto.BuildSuccessResponse(header, nil), nil
	case proto.OpReadAt:
		p.dataOnce.Do(func() { close(p.dataStarted) })
		<-p.releaseData
		return proto.BuildSuccessResponse(header, nil), nil
	case proto.OpConnHeartbeat:
		p.heartbeatOnce.Do(func() { close(p.heartbeatSeen) })
		return proto.BuildSuccessResponse(header, nil), nil
	default:
		return nil, errors.New("unexpected test opcode")
	}
}

func (p *blockingConnectionParent) release() {
	p.releaseOnce.Do(func() { close(p.releaseData) })
}

func (p *blockingConnectionParent) CloseConnectionWithReason(uint64, uint16) {}

func connectionPayload(opCode uint8, requestID uint64, sessionID uint64) []byte {
	body := []byte(nil)
	if opCode == proto.OpSessionOpen {
		body = proto.BuildSessionOpenRequestBody(1)
	}
	if opCode == proto.OpReadAt {
		body = proto.BuildReadBody(0, 1)
	}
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

func (p *recordingParent) HandleFrame(context.Context, *State, frameclass.Frame) ([]byte, error) {
	return nil, p.handleErr
}

func (p *recordingParent) CloseConnectionWithReason(connectionID uint64, reason uint16) {
	if p.reasonCh == nil {
		p.reasonCh = make(chan uint16, 1)
	}
	p.reasonCh <- reason
}

func (p *recordingParent) closeReason() uint16 {
	if p.reasonCh == nil {
		return 0
	}
	select {
	case reason := <-p.reasonCh:
		return reason
	default:
		return 0
	}
}

func openConnectionSession(t *testing.T, c net.Conn) {
	t.Helper()
	_ = c.SetDeadline(time.Now().Add(3 * time.Second))
	defer c.SetDeadline(time.Time{})
	for _, payload := range [][]byte{connectionPayload(proto.OpSessionOpen, 101, 0), connectionPayload(proto.OpSessionResume, 102, 7)} {
		if err := frame.WriteFrame(c, payload); err != nil {
			t.Fatal(err)
		}
		resp, err := frame.ReadFrameInto(c, make([]byte, frame.MaxPayloadSize))
		if err != nil {
			t.Fatal(err)
		}
		if h, err := proto.ParseHeader(resp); err != nil || h.StatusCode != proto.StatusOK || h.SessionID != 7 {
			t.Fatal(h, err)
		}
	}
}
