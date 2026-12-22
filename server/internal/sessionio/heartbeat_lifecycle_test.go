package sessionio

import (
	"bytes"
	"errors"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

func TestRuntimePrioritizesControlResponsesOverQueuedNormalWrites(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	handler := &stubHandler{
		responses: [][]byte{
			buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil),
		},
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)

	done := make(chan error, 1)
	go func() {
		done <- runtime.Run()
	}()

	writeDone := make(chan error, 2)
	go func() { writeDone <- runtime.writer.WritePayload([]byte("normal-one")) }()
	conn.waitFirstFrameStarted(t)
	go func() { writeDone <- runtime.writer.WritePayload([]byte("normal-two")) }()
	conn.enqueueReadPayload(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	time.Sleep(10 * time.Millisecond)
	conn.releaseFirstFrame()

	first := conn.readWrittenPayload(t)
	if string(first) != "normal-one" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}

	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse response frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat || secondHeader.Flags != proto.FlagResponse {
		t.Fatalf("unexpected response header: %+v", secondHeader)
	}

	third := conn.readWrittenPayload(t)
	if string(third) != "normal-two" {
		t.Fatalf("unexpected third frame: %q", string(third))
	}

	for i := 0; i < 2; i++ {
		if err := <-writeDone; err != nil {
			t.Fatalf("normal write %d failed: %v", i, err)
		}
	}

	if err := conn.Close(); err != nil {
		t.Fatalf("close conn: %v", err)
	}
	select {
	case err := <-done:
		if err != nil && !errors.Is(err, writer.ErrConnectionClosed) {
			t.Fatalf("runtime returned error: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("runtime did not stop after connection close")
	}
}

func TestRuntimeDoesNotStarveHeartbeatBehindBlockedDataHandler(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &blockingHandler{
		dataStarted:   make(chan struct{}),
		releaseData:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}

	conn.enqueueReadPayload(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	select {
	case <-handler.heartbeatSeen:
	case <-time.After(100 * time.Millisecond):
		handler.release()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Fatal("runtime did not stop after releasing blocked data handler")
		}
		t.Fatal("heartbeat was starved behind a blocked data handler")
	}

	handler.release()
	conn.Close()
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after test completion")
	}
}

func TestRuntimeRunsDataWhileLifecycleHandlerIsBlocked(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &blockingLifecycleHandler{
		lifecycleStarted: make(chan struct{}),
		releaseLifecycle: make(chan struct{}),
		dataSeen:         make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpSessionOpen, 0, 0, proto.BuildSessionOpenRequestBody(9)))
	select {
	case <-handler.lifecycleStarted:
	case <-time.After(time.Second):
		runtime.Close()
		t.Fatal("lifecycle handler did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.dataSeen:
	case <-time.After(time.Second):
		close(handler.releaseLifecycle)
		runtime.Close()
		t.Fatal("data handler was starved behind blocked lifecycle handler")
	}

	close(handler.releaseLifecycle)
	if err := runtime.Close(); err != nil {
		t.Fatalf("close runtime: %v", err)
	}
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after lifecycle concurrency test")
	}
}

func TestRuntimeKeepsHeartbeatAliveAtThreeMbps(t *testing.T) {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer listener.Close()

	clientConn, err := net.Dial("tcp", listener.Addr().String())
	if err != nil {
		t.Fatalf("dial: %v", err)
	}
	defer clientConn.Close()

	serverConn, err := listener.Accept()
	if err != nil {
		t.Fatalf("accept: %v", err)
	}
	limitedConn := &rateLimitedConn{
		Conn:           serverConn,
		bytesPerSecond: 375_000,
		writeStarted:   make(chan struct{}),
	}
	handler := &bandwidthHandler{
		dataResponse:  bytes.Repeat([]byte{0xA5}, frame.MaxPayloadSize-proto.HeaderSize),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(limitedConn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	const dataRequestCount = 6
	const heartbeatRequestCount = 3
	for index := 0; index < dataRequestCount; index++ {
		if err := frame.WriteFrame(clientConn, buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096))); err != nil {
			t.Fatalf("write data request %d: %v", index, err)
		}
		if (index+1)%2 == 0 {
			requestID := uint64(dataRequestCount + (index / 2) + 1)
			if err := frame.WriteFrame(clientConn, buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
				t.Fatalf("write heartbeat request %d: %v", requestID, err)
			}
		}
	}
	select {
	case <-limitedConn.writeStarted:
	case <-time.After(time.Second):
		t.Fatal("large response did not start physical write")
	}

	select {
	case <-handler.heartbeatSeen:
	case <-time.After(time.Second):
		t.Fatal("heartbeat handler was starved at 3Mbps")
	}

	buffer := make([]byte, frame.MaxPayloadSize)
	dataResponses := 0
	heartbeatResponses := 0
	for index := 0; index < dataRequestCount+heartbeatRequestCount; index++ {
		response, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read sustained response %d: %v", index, err)
		}
		header, err := proto.ParseHeader(response)
		if err != nil {
			t.Fatalf("parse sustained response %d: %v", index, err)
		}
		switch header.OpCode {
		case proto.OpReadAt:
			dataResponses++
			if len(response) != frame.MaxPayloadSize {
				t.Fatalf("unexpected large response size: %d", len(response))
			}
		case proto.OpConnHeartbeat:
			heartbeatResponses++
			if header.Flags != proto.FlagResponse {
				t.Fatalf("unexpected heartbeat response: %+v", header)
			}
		default:
			t.Fatalf("unexpected sustained response opcode: %d", header.OpCode)
		}
	}
	if dataResponses != dataRequestCount || heartbeatResponses != heartbeatRequestCount {
		t.Fatalf("unexpected sustained response counts: data=%d heartbeat=%d", dataResponses, heartbeatResponses)
	}
	metrics := runtime.Metrics()
	if metrics.ControlFramesRead != heartbeatRequestCount ||
		metrics.ControlHandlersStarted != heartbeatRequestCount ||
		metrics.ControlResponsesEnqueued != heartbeatRequestCount {
		t.Fatalf("unexpected control metrics: %+v", metrics)
	}
	deadline := time.Now().Add(time.Second)
	for metrics.UrgentWritesCompleted != heartbeatRequestCount && time.Now().Before(deadline) {
		time.Sleep(time.Millisecond)
		metrics = runtime.Metrics()
	}
	if metrics.UrgentWritesStarted != heartbeatRequestCount || metrics.UrgentWritesCompleted != heartbeatRequestCount {
		t.Fatalf("unexpected urgent write metrics: %+v", metrics)
	}

	if err := runtime.Close(); err != nil {
		t.Fatalf("close runtime: %v", err)
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("runtime returned error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after bandwidth test")
	}
}
