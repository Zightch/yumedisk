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
)

func TestReadFrameIntoAndWriteFrame(t *testing.T) {
	t.Parallel()

	var stream bytes.Buffer
	payload := []byte("hello")
	if err := frame.WriteFrame(&stream, payload); err != nil {
		t.Fatalf("WriteFrame returned error: %v", err)
	}

	buffer := make([]byte, frame.MaxPayloadSize)
	got, err := frame.ReadFrameInto(&stream, buffer)
	if err != nil {
		t.Fatalf("ReadFrameInto returned error: %v", err)
	}
	if string(got) != "hello" {
		t.Fatalf("payload mismatch: got %q", string(got))
	}
}

func TestWriteFrameCompletesShortWrites(t *testing.T) {
	t.Parallel()

	var stream shortWriter
	stream.max = 1
	if err := frame.WriteFrame(&stream, []byte("hello")); err != nil {
		t.Fatalf("WriteFrame returned error: %v", err)
	}

	got, err := frame.ReadFrameInto(&stream.Buffer, make([]byte, frame.MaxPayloadSize))
	if err != nil {
		t.Fatalf("ReadFrameInto returned error: %v", err)
	}
	if string(got) != "hello" {
		t.Fatalf("payload mismatch: got %q", string(got))
	}
}

func TestReadFrameIntoRejectsSmallBuffer(t *testing.T) {
	t.Parallel()

	var stream bytes.Buffer
	if err := frame.WriteFrame(&stream, []byte("hello")); err != nil {
		t.Fatalf("WriteFrame returned error: %v", err)
	}

	_, err := frame.ReadFrameInto(&stream, make([]byte, 4))
	if !errors.Is(err, frame.ErrBufferTooSmall) {
		t.Fatalf("expected frame.ErrBufferTooSmall, got %v", err)
	}
}

func TestRuntimeRunsAcceptedConnectionLoop(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()

	handler := &stubHandler{
		responses: [][]byte{
			[]byte("resp-1"),
			[]byte("resp-2"),
		},
	}
	runtime := NewRuntimeWithProfile(serverConn, handler, frameclass.ClientFacingProfile, 0)

	done := make(chan error, 1)
	go func() {
		done <- runtime.Run()
	}()

	if err := frame.WriteFrame(clientConn, buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
		t.Fatalf("write request 1: %v", err)
	}
	buffer := make([]byte, frame.MaxPayloadSize)
	resp1, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read response 1: %v", err)
	}
	resp1Copy := append([]byte(nil), resp1...)

	if err := frame.WriteFrame(clientConn, buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
		t.Fatalf("write request 2: %v", err)
	}
	resp2, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read response 2: %v", err)
	}
	resp2Copy := append([]byte(nil), resp2...)

	if string(resp1Copy) != "resp-1" {
		t.Fatalf("response 1 mismatch: %q", string(resp1Copy))
	}
	if string(resp2Copy) != "resp-2" {
		t.Fatalf("response 2 mismatch: %q", string(resp2Copy))
	}

	if err := clientConn.Close(); err != nil {
		t.Fatalf("close client conn: %v", err)
	}

	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("runtime run returned error: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("runtime did not stop after connection close")
	}

	handler.mu.Lock()
	defer handler.mu.Unlock()
	if len(handler.payloads) != 2 {
		t.Fatalf("handler payload count mismatch: %d", len(handler.payloads))
	}
}

func TestRuntimeReadsHeartbeatWithBoundedDataAdmissionBacklog(t *testing.T) {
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

	for index := byte(0); index < dataPipelineCapacity; index++ {
		conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	}
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	select {
	case <-handler.heartbeatSeen:
	case <-time.After(time.Second):
		handler.release()
		conn.Close()
		<-done
		t.Fatal("heartbeat was blocked by a full execution window and data backlog")
	}

	handler.release()
	conn.Close()
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after data admission test")
	}
}

func TestRuntimeReadsHeartbeatAfterFullTCPDataAdmission(t *testing.T) {
	t.Parallel()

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

	handler := &blockingHandler{
		dataStarted:   make(chan struct{}),
		releaseData:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(serverConn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	for index := byte(0); index < dataPipelineCapacity; index++ {
		if err := frame.WriteFrame(clientConn, buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096))); err != nil {
			t.Fatalf("write data frame %d: %v", index, err)
		}
	}
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}

	if err := frame.WriteFrame(clientConn, buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
		t.Fatalf("write heartbeat: %v", err)
	}
	select {
	case <-handler.heartbeatSeen:
	case <-time.After(time.Second):
		handler.release()
		_ = runtime.Close()
		<-done
		t.Fatal("heartbeat was blocked after TCP data admission became full")
	}

	handler.release()
	buffer := make([]byte, frame.MaxPayloadSize)
	for index := 0; index < dataPipelineCapacity+1; index++ {
		if _, err := frame.ReadFrameInto(clientConn, buffer); err != nil {
			t.Fatalf("read response %d: %v", index, err)
		}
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
		t.Fatal("runtime did not stop after TCP admission test")
	}
}

func TestAdmissionBackpressureClearsWhenWorkerExits(t *testing.T) {
	c := newScriptedConn(false)
	h := &blockingHandler{dataStarted: make(chan struct{}), releaseData: make(chan struct{}), heartbeatSeen: make(chan struct{})}
	r := NewRuntimeWithProfile(c, h, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	defer h.release()
	s := activateSession(r, 7)
	go r.Run()
	for range dataPipelineCapacity + 1 {
		c.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	}
	c.enqueueReadPayload(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	deadline := time.Now().Add(2 * time.Second)
	for {
		r.sessionMu.Lock()
		n := s.replies.pending
		r.sessionMu.Unlock()
		if n == dataPipelineCapacity+1 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("did not reach admission boundary")
		}
		time.Sleep(time.Millisecond)
	}
	select {
	case <-h.heartbeatSeen:
		t.Fatal("reader bypassed bounded pipeline")
	default:
	}
	h.release()
	select {
	case <-h.heartbeatSeen:
	case <-time.After(time.Second):
		t.Fatal("reader did not resume after worker release")
	}
	for range dataPipelineCapacity + 2 {
		c.readWrittenPayload(t)
	}
}
