package transport

import (
	"bytes"
	"context"
	"errors"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/server/internal/proto"
)

type stubHandler struct {
	mu        sync.Mutex
	payloads  [][]byte
	responses [][]byte
	err       error
}

func (h *stubHandler) HandlePayload(payload []byte) ([]byte, error) {
	h.mu.Lock()
	defer h.mu.Unlock()

	copied := make([]byte, len(payload))
	copy(copied, payload)
	h.payloads = append(h.payloads, copied)

	if h.err != nil {
		return nil, h.err
	}
	if len(h.responses) == 0 {
		return nil, nil
	}

	response := h.responses[0]
	h.responses = h.responses[1:]
	return response, nil
}

type blockingHandler struct {
	dataStarted     chan struct{}
	dataStartedOnce sync.Once
	releaseData     chan struct{}
	releaseDataOnce sync.Once
	heartbeatSeen   chan struct{}
	heartbeatOnce   sync.Once
}

type blockingLifecycleHandler struct {
	lifecycleStarted chan struct{}
	releaseLifecycle chan struct{}
	dataSeen         chan struct{}
	lifecycleOnce    sync.Once
	dataOnce         sync.Once
}

func (h *blockingLifecycleHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	switch header.OpCode {
	case proto.OpSessionOpen:
		h.lifecycleOnce.Do(func() { close(h.lifecycleStarted) })
		<-h.releaseLifecycle
		return buildPayload(proto.OpSessionOpen, proto.FlagResponse, 0, nil), nil
	case proto.OpReadAt:
		h.dataOnce.Do(func() { close(h.dataSeen) })
		return buildPayload(proto.OpReadAt, proto.FlagResponse, header.SessionID, nil), nil
	default:
		return nil, errors.New("unexpected lifecycle concurrency test opcode")
	}
}

type pipelineHandler struct {
	dataSeen       chan struct{}
	dataCount      atomic.Int32
	secondSeenOnce sync.Once
}

func (h *pipelineHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	if header.OpCode != proto.OpReadAt {
		return nil, errors.New("unexpected test payload")
	}
	if h.dataCount.Add(1) == 2 {
		h.secondSeenOnce.Do(func() { close(h.dataSeen) })
	}
	return buildPayload(proto.OpReadAt, proto.FlagResponse, header.SessionID, nil), nil
}

type parallelReadHandler struct {
	started     chan struct{}
	secondStart chan struct{}
	readCount   atomic.Int32
	release     chan struct{}
}

func (h *parallelReadHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	if header.OpCode != proto.OpReadAt {
		return nil, errors.New("unexpected test payload")
	}
	switch h.readCount.Add(1) {
	case 1:
		close(h.started)
	case 2:
		close(h.secondStart)
	}
	<-h.release
	return buildPayload(proto.OpReadAt, proto.FlagResponse, header.SessionID, nil), nil
}

type orderedWriteHandler struct {
	firstStarted  chan struct{}
	secondStarted chan struct{}
	releaseFirst  chan struct{}
	releaseOnce   sync.Once
	writeCount    atomic.Int32
}

type writeReadBarrierHandler struct {
	writeStarted chan struct{}
	readStarted  chan struct{}
	releaseWrite chan struct{}
	writeOnce    sync.Once
	readOnce     sync.Once
	releaseOnce  sync.Once
}

type closeBarrierHandler struct {
	firstReadStarted  chan struct{}
	secondReadStarted chan struct{}
	closeStarted      chan struct{}
	releaseFirstRead  chan struct{}
	releaseClose      chan struct{}
	firstReadOnce     sync.Once
	secondReadOnce    sync.Once
	closeOnce         sync.Once
	releaseReadOnce   sync.Once
	releaseCloseOnce  sync.Once
	readCount         atomic.Int32
}

type bandwidthHandler struct {
	dataResponse  []byte
	heartbeatSeen chan struct{}
	heartbeatOnce sync.Once
}

type cancellableDataHandler struct {
	started  chan struct{}
	canceled chan struct{}
	start    sync.Once
	cancel   sync.Once
}

func (h *cancellableDataHandler) HandlePayload(payload []byte) ([]byte, error) {
	return nil, errors.New("unexpected non-context data handler call")
}

func (h *cancellableDataHandler) HandlePayloadContext(ctx context.Context, payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	if header.OpCode != proto.OpReadAt {
		return nil, errors.New("unexpected cancellable test opcode")
	}
	h.start.Do(func() { close(h.started) })
	<-ctx.Done()
	h.cancel.Do(func() { close(h.canceled) })
	return nil, ctx.Err()
}

type closeDiscardHandler struct {
	readStarted  chan struct{}
	releaseRead  chan struct{}
	closeStarted chan struct{}
	readOnce     sync.Once
	closeOnce    sync.Once
}

func (h *closeDiscardHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	switch header.OpCode {
	case proto.OpReadAt:
		h.readOnce.Do(func() { close(h.readStarted) })
		<-h.releaseRead
		return buildPayload(proto.OpReadAt, proto.FlagResponse, header.SessionID, nil), nil
	case proto.OpSessionCloseNotice:
		h.closeOnce.Do(func() { close(h.closeStarted) })
		return nil, nil
	default:
		return nil, errors.New("unexpected close discard test opcode")
	}
}

func (h *bandwidthHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	switch header.OpCode {
	case proto.OpReadAt:
		return buildPayload(proto.OpReadAt, proto.FlagResponse, header.SessionID, h.dataResponse), nil
	case proto.OpConnHeartbeat:
		h.heartbeatOnce.Do(func() { close(h.heartbeatSeen) })
		return buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil), nil
	default:
		return nil, errors.New("unexpected test payload")
	}
}

func (h *orderedWriteHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	if header.OpCode != proto.OpWriteAt {
		return nil, errors.New("unexpected test payload")
	}
	switch h.writeCount.Add(1) {
	case 1:
		close(h.firstStarted)
		<-h.releaseFirst
	case 2:
		close(h.secondStarted)
	}
	return buildPayload(proto.OpWriteAt, proto.FlagResponse, header.SessionID, nil), nil
}

func (h *orderedWriteHandler) release() {
	h.releaseOnce.Do(func() { close(h.releaseFirst) })
}

func (h *writeReadBarrierHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	switch header.OpCode {
	case proto.OpWriteAt:
		h.writeOnce.Do(func() { close(h.writeStarted) })
		<-h.releaseWrite
	case proto.OpReadAt:
		h.readOnce.Do(func() { close(h.readStarted) })
	default:
		return nil, errors.New("unexpected test opcode")
	}
	return buildPayload(header.OpCode, proto.FlagResponse, header.SessionID, nil), nil
}

func (h *writeReadBarrierHandler) release() {
	h.releaseOnce.Do(func() { close(h.releaseWrite) })
}

func (h *closeBarrierHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	switch header.OpCode {
	case proto.OpReadAt:
		if h.readCount.Add(1) == 1 {
			h.firstReadOnce.Do(func() { close(h.firstReadStarted) })
			<-h.releaseFirstRead
		} else {
			h.secondReadOnce.Do(func() { close(h.secondReadStarted) })
		}
	case proto.OpSessionCloseNotice:
		h.closeOnce.Do(func() { close(h.closeStarted) })
		<-h.releaseClose
	default:
		return nil, errors.New("unexpected test opcode")
	}
	if header.OpCode == proto.OpSessionCloseNotice {
		return nil, nil
	}
	return buildPayload(header.OpCode, proto.FlagResponse, header.SessionID, nil), nil
}

func (h *closeBarrierHandler) releaseRead() {
	h.releaseReadOnce.Do(func() { close(h.releaseFirstRead) })
}

func (h *closeBarrierHandler) releaseCloseHandler() {
	h.releaseCloseOnce.Do(func() { close(h.releaseClose) })
}

func (h *blockingHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}

	switch header.OpCode {
	case proto.OpReadAt:
		h.dataStartedOnce.Do(func() { close(h.dataStarted) })
		<-h.releaseData
		return buildPayload(proto.OpReadAt, proto.FlagResponse, header.SessionID, nil), nil
	case proto.OpConnHeartbeat:
		h.heartbeatOnce.Do(func() { close(h.heartbeatSeen) })
		return buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil), nil
	default:
		return nil, errors.New("unexpected test payload")
	}
}

func (h *blockingHandler) release() {
	h.releaseDataOnce.Do(func() { close(h.releaseData) })
}

func TestReadFrameIntoAndWriteFrame(t *testing.T) {
	t.Parallel()

	var stream bytes.Buffer
	payload := []byte("hello")
	if err := WriteFrame(&stream, payload); err != nil {
		t.Fatalf("WriteFrame returned error: %v", err)
	}

	buffer := make([]byte, MaxPayloadSize)
	got, err := ReadFrameInto(&stream, buffer)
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
	if err := WriteFrame(&stream, []byte("hello")); err != nil {
		t.Fatalf("WriteFrame returned error: %v", err)
	}

	got, err := ReadFrameInto(&stream.Buffer, make([]byte, MaxPayloadSize))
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
	if err := WriteFrame(&stream, []byte("hello")); err != nil {
		t.Fatalf("WriteFrame returned error: %v", err)
	}

	_, err := ReadFrameInto(&stream, make([]byte, 4))
	if !errors.Is(err, ErrBufferTooSmall) {
		t.Fatalf("expected ErrBufferTooSmall, got %v", err)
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
	runtime := NewRuntime(serverConn, handler)

	done := make(chan error, 1)
	go func() {
		done <- runtime.Run()
	}()

	if err := WriteFrame(clientConn, []byte("req-1")); err != nil {
		t.Fatalf("write request 1: %v", err)
	}
	buffer := make([]byte, MaxPayloadSize)
	resp1, err := ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read response 1: %v", err)
	}
	resp1Copy := append([]byte(nil), resp1...)

	if err := WriteFrame(clientConn, []byte("req-2")); err != nil {
		t.Fatalf("write request 2: %v", err)
	}
	resp2, err := ReadFrameInto(clientConn, buffer)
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

func TestValidateUrgentControlPayloadAcceptsConfiguredControlFrames(t *testing.T) {
	t.Parallel()

	allowed := [][]byte{
		buildPayload(proto.OpAuthStart, 0, 0, nil),
		buildPayload(proto.OpAuthStart, proto.FlagResponse, 0, nil),
		buildPayload(proto.OpSessionOpen, 0, 0, nil),
		buildPayload(proto.OpSessionDescribe, proto.FlagResponse, 7, nil),
		buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil),
		buildPayload(proto.OpLinkHeartbeat, proto.FlagResponse, 0, proto.BuildLinkHeartbeatBody(9)),
		buildPayload(proto.OpSessionCloseNotice, proto.FlagNotice, 7, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)),
		buildPayload(proto.OpStorerRegister, proto.FlagResponse, 0, nil),
	}
	for _, payload := range allowed {
		if err := ValidateUrgentControlPayload(payload); err != nil {
			t.Fatalf("expected control payload to pass gate: %v", err)
		}
	}

	disallowed := [][]byte{
		buildPayload(proto.OpReadAt, 0, 7, []byte{1, 2, 3}),
		buildPayload(proto.OpWriteAt, 0, 7, []byte{1, 2, 3}),
		buildPayload(proto.OpSessionDataChangedNotice, proto.FlagNotice, 7, nil),
	}
	for _, payload := range disallowed {
		if err := ValidateUrgentControlPayload(payload); err == nil {
			t.Fatal("expected business payload to fail urgent gate")
		}
	}
}

func TestPriorityWriterPrioritizesUrgentAfterCurrentFrame(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	doneCh := make(chan error, 3)
	go func() { doneCh <- writer.WritePayload([]byte("normal-one")) }()
	conn.waitFirstFrameStarted(t)
	go func() { doneCh <- writer.WritePayload([]byte("normal-two")) }()
	go func() {
		doneCh <- writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil))
	}()
	time.Sleep(10 * time.Millisecond)
	conn.releaseFirstFrame()

	first := conn.readWrittenPayload(t)
	if string(first) != "normal-one" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}

	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse urgent frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat || secondHeader.Flags != proto.FlagResponse {
		t.Fatalf("unexpected urgent frame header: %+v", secondHeader)
	}

	third := conn.readWrittenPayload(t)
	if string(third) != "normal-two" {
		t.Fatalf("unexpected third frame: %q", string(third))
	}

	for i := 0; i < 3; i++ {
		if err := <-doneCh; err != nil {
			t.Fatalf("write %d failed: %v", i, err)
		}
	}
}

func TestPriorityWriterKeepsHeartbeatSlotWhenUrgentQueueIsFull(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("normal-one")); err != nil {
		t.Fatalf("enqueue first normal frame: %v", err)
	}
	conn.waitFirstFrameStarted(t)

	for index := 0; index < urgentQueueCapacity; index++ {
		if err := writer.WriteUrgentControl(buildPayload(proto.OpAuthStart, 0, 0, nil)); err != nil {
			t.Fatalf("enqueue urgent frame %d: %v", index, err)
		}
	}

	heartbeatDone := make(chan error, 1)
	go func() {
		heartbeatDone <- writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	}()
	select {
	case err := <-heartbeatDone:
		if err != nil {
			t.Fatalf("enqueue heartbeat: %v", err)
		}
	case <-time.After(200 * time.Millisecond):
		conn.Close()
		t.Fatal("heartbeat enqueue was blocked by a full urgent queue")
	}

	conn.releaseFirstFrame()
	if first := conn.readWrittenPayload(t); string(first) != "normal-one" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}
	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse heartbeat frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat {
		t.Fatalf("heartbeat did not precede queued urgent controls: %+v", secondHeader)
	}
}

func TestPriorityWriterKeepsHeartbeatProgressWhenNormalQueueIsFull(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("normal-current")); err != nil {
		t.Fatalf("enqueue current normal frame: %v", err)
	}
	conn.waitFirstFrameStarted(t)
	for index := 0; index < normalQueueCapacity; index++ {
		if err := writer.WritePayload([]byte("normal-queued")); err != nil {
			t.Fatalf("enqueue normal frame %d: %v", index, err)
		}
	}

	heartbeatDone := make(chan error, 1)
	go func() {
		heartbeatDone <- writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	}()
	select {
	case err := <-heartbeatDone:
		if err != nil {
			t.Fatalf("enqueue heartbeat: %v", err)
		}
	case <-time.After(200 * time.Millisecond):
		conn.Close()
		t.Fatal("heartbeat enqueue was blocked by a full normal queue")
	}

	conn.releaseFirstFrame()
	if first := conn.readWrittenPayload(t); string(first) != "normal-current" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}
	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse heartbeat frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat {
		t.Fatalf("heartbeat did not precede queued normal frames: %+v", secondHeader)
	}
}

func TestRuntimePrioritizesControlResponsesOverQueuedNormalWrites(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	handler := &stubHandler{
		responses: [][]byte{
			buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil),
		},
	}
	runtime := NewRuntime(conn, handler)

	done := make(chan error, 1)
	go func() {
		done <- runtime.Run()
	}()

	writeDone := make(chan error, 2)
	go func() { writeDone <- runtime.WritePayload([]byte("normal-one")) }()
	conn.waitFirstFrameStarted(t)
	go func() { writeDone <- runtime.WritePayload([]byte("normal-two")) }()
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
		if err != nil && !errors.Is(err, ErrConnectionClosed) {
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
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{1}))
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
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpSessionOpen, 0, 0, nil))
	select {
	case <-handler.lifecycleStarted:
	case <-time.After(time.Second):
		runtime.Close()
		t.Fatal("lifecycle handler did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, nil))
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

func TestRuntimeCancelsActiveDataHandlerOnClose(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &cancellableDataHandler{
		started:  make(chan struct{}),
		canceled: make(chan struct{}),
	}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{1}))
	select {
	case <-handler.started:
	case <-time.After(time.Second):
		t.Fatal("cancellable data handler did not start")
	}
	if err := runtime.Close(); err != nil {
		t.Fatalf("close runtime: %v", err)
	}
	select {
	case <-handler.canceled:
	case <-time.After(time.Second):
		t.Fatal("runtime close did not cancel active data handler")
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("runtime returned error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after cancelling data handler")
	}
}

func TestRuntimeDropsInFlightDataResponseAfterSessionClose(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &closeDiscardHandler{
		readStarted:  make(chan struct{}),
		releaseRead:  make(chan struct{}),
		closeStarted: make(chan struct{}),
	}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{1}))
	select {
	case <-handler.readStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}
	conn.enqueueReadPayload(buildPayload(
		proto.OpSessionCloseNotice,
		proto.FlagNotice,
		7,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	))
	select {
	case <-handler.closeStarted:
	case <-time.After(time.Second):
		t.Fatal("session close handler did not start")
	}
	close(handler.releaseRead)

	select {
	case payload := <-conn.writtenFrames:
		t.Fatalf("in-flight data response was written after session close: %x", payload)
	case <-time.After(100 * time.Millisecond):
	}

	if err := runtime.Close(); err != nil {
		t.Fatalf("close runtime: %v", err)
	}
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after close discard test")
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
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	for index := byte(0); index < dataPipelineCapacity; index++ {
		conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{index}))
	}
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}
	snapshot := runtime.DebugSnapshot()
	if snapshot.DataActive == 0 || snapshot.DataSlotsUsed == 0 {
		t.Fatalf("data pipeline state was not captured: %+v", snapshot)
	}
	if snapshot.DataOldestActiveOpCode != proto.OpReadAt || snapshot.DataOldestActiveID == 0 {
		t.Fatalf("oldest active readat was not captured: %+v", snapshot)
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
	runtime := NewRuntime(serverConn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	for index := byte(0); index < dataPipelineCapacity; index++ {
		if err := WriteFrame(clientConn, buildPayload(proto.OpReadAt, 0, 7, []byte{index})); err != nil {
			t.Fatalf("write data frame %d: %v", index, err)
		}
	}
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}

	if err := WriteFrame(clientConn, buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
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
	buffer := make([]byte, MaxPayloadSize)
	for index := 0; index < dataPipelineCapacity+1; index++ {
		if _, err := ReadFrameInto(clientConn, buffer); err != nil {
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

func TestRuntimeAcceptsNextDataFrameWhilePreviousResponseIsBlocked(t *testing.T) {
	conn := newScriptedConn(true)
	defer conn.Close()

	handler := &pipelineHandler{dataSeen: make(chan struct{})}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{1}))
	conn.waitFirstFrameStarted(t)
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{2}))

	select {
	case <-handler.dataSeen:
	case <-time.After(200 * time.Millisecond):
		conn.releaseFirstFrame()
		conn.Close()
		<-done
		t.Fatal("second data frame was blocked behind the first physical response")
	}

	conn.releaseFirstFrame()
	first := conn.readWrittenPayload(t)
	second := conn.readWrittenPayload(t)
	for _, payload := range [][]byte{first, second} {
		header, err := proto.ParseHeader(payload)
		if err != nil {
			t.Fatalf("parse response: %v", err)
		}
		if header.OpCode != proto.OpReadAt || header.Flags != proto.FlagResponse {
			t.Fatalf("unexpected response header: %+v", header)
		}
	}

	conn.Close()
	select {
	case err := <-done:
		if err != nil && !errors.Is(err, ErrConnectionClosed) {
			t.Fatalf("runtime returned error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after pipeline test")
	}
}

func TestRuntimeRunsConsecutiveReadsInParallel(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &parallelReadHandler{
		started:     make(chan struct{}),
		secondStart: make(chan struct{}),
		release:     make(chan struct{}),
	}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		close(handler.release)
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after parallel read test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{1}))
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{2}))
	select {
	case <-handler.started:
	case <-time.After(time.Second):
		t.Fatal("first read did not start")
	}
	select {
	case <-handler.secondStart:
	case <-time.After(time.Second):
		t.Fatal("second read did not start while first read was active")
	}
}

func TestRuntimeSerializesWritesWithinOneSession(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &orderedWriteHandler{
		firstStarted:  make(chan struct{}),
		secondStarted: make(chan struct{}),
		releaseFirst:  make(chan struct{}),
	}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.release()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after ordered write test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpWriteAt, 0, 7, []byte{1}))
	select {
	case <-handler.firstStarted:
	case <-time.After(time.Second):
		t.Fatal("first write did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpWriteAt, 0, 7, []byte{2}))
	select {
	case <-handler.secondStarted:
		t.Fatal("second write started before first write completed")
	case <-time.After(100 * time.Millisecond):
	}

	handler.release()
	select {
	case <-handler.secondStarted:
	case <-time.After(time.Second):
		t.Fatal("second write did not start after first write completed")
	}
}

func TestRuntimeDoesNotRunReadBeforePreviousWriteCompletes(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &writeReadBarrierHandler{
		writeStarted: make(chan struct{}),
		readStarted:  make(chan struct{}),
		releaseWrite: make(chan struct{}),
	}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.release()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after read-after-write barrier test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpWriteAt, 0, 7, []byte{1}))
	select {
	case <-handler.writeStarted:
	case <-time.After(time.Second):
		t.Fatal("write did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{2}))

	select {
	case <-handler.readStarted:
		t.Fatal("read started before the previous write completed")
	case <-time.After(100 * time.Millisecond):
	}

	handler.release()
	select {
	case <-handler.readStarted:
	case <-time.After(time.Second):
		t.Fatal("read did not start after the previous write completed")
	}
}

func TestRuntimeHoldsDataBehindSessionCloseBarrier(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &closeBarrierHandler{
		firstReadStarted:  make(chan struct{}),
		secondReadStarted: make(chan struct{}),
		closeStarted:      make(chan struct{}),
		releaseFirstRead:  make(chan struct{}),
		releaseClose:      make(chan struct{}),
	}
	runtime := NewRuntime(conn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.releaseCloseHandler()
		handler.releaseRead()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after close barrier test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{1}))
	select {
	case <-handler.firstReadStarted:
	case <-time.After(time.Second):
		t.Fatal("first read did not start")
	}
	conn.enqueueReadPayload(buildPayload(
		proto.OpSessionCloseNotice,
		proto.FlagNotice,
		7,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	))
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, []byte{2}))
	select {
	case <-handler.closeStarted:
	case <-time.After(time.Second):
		t.Fatal("close handler did not start")
	}

	select {
	case <-handler.secondReadStarted:
		t.Fatal("data crossed an active session close barrier")
	case <-time.After(100 * time.Millisecond):
	}

	handler.releaseCloseHandler()
	select {
	case <-handler.secondReadStarted:
	case <-time.After(time.Second):
		t.Fatal("data did not pass the session close barrier after close completed")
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
		dataResponse:  bytes.Repeat([]byte{0xA5}, MaxPayloadSize-proto.HeaderSize),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := NewRuntime(limitedConn, handler)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	const dataRequestCount = 6
	const heartbeatRequestCount = 3
	for index := 0; index < dataRequestCount; index++ {
		if err := WriteFrame(clientConn, buildPayload(proto.OpReadAt, 0, uint64(index+1), nil)); err != nil {
			t.Fatalf("write data request %d: %v", index, err)
		}
		if (index+1)%2 == 0 {
			requestID := uint64(dataRequestCount + (index / 2) + 1)
			if err := WriteFrame(clientConn, buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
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

	buffer := make([]byte, MaxPayloadSize)
	dataResponses := 0
	heartbeatResponses := 0
	for index := 0; index < dataRequestCount+heartbeatRequestCount; index++ {
		response, err := ReadFrameInto(clientConn, buffer)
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
			if len(response) != MaxPayloadSize {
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

func buildPayload(opCode uint8, flags uint8, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	requestID := uint64(1)
	if flags == proto.FlagNotice {
		requestID = 0
	}
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		Flags:           flags,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

type scriptedConn struct {
	readMu   sync.Mutex
	readCond *sync.Cond
	readBuf  bytes.Buffer

	writeMu           sync.Mutex
	pendingFrame      []byte
	writtenFrames     chan []byte
	firstFrameStarted chan struct{}
	firstFrameRelease chan struct{}
	blockFirstFrame   bool
	firstFrameSeen    bool

	closed atomic.Bool
}

type rateLimitedConn struct {
	net.Conn
	bytesPerSecond int64
	writeStarted   chan struct{}
	writeOnce      sync.Once
}

func (c *rateLimitedConn) Write(p []byte) (int, error) {
	c.writeOnce.Do(func() { close(c.writeStarted) })
	delay := time.Duration((int64(len(p)) * int64(time.Second)) / c.bytesPerSecond)
	if delay > 0 {
		time.Sleep(delay)
	}
	return c.Conn.Write(p)
}

func newScriptedConn(blockFirstFrame bool) *scriptedConn {
	conn := &scriptedConn{
		writtenFrames:     make(chan []byte, 8),
		firstFrameStarted: make(chan struct{}),
		firstFrameRelease: make(chan struct{}),
		blockFirstFrame:   blockFirstFrame,
	}
	conn.readCond = sync.NewCond(&conn.readMu)
	return conn
}

func (c *scriptedConn) Read(p []byte) (int, error) {
	c.readMu.Lock()
	defer c.readMu.Unlock()

	for {
		if c.readBuf.Len() > 0 {
			return c.readBuf.Read(p)
		}
		if c.closed.Load() {
			return 0, ErrConnectionClosed
		}
		c.readCond.Wait()
	}
}

func (c *scriptedConn) Write(p []byte) (int, error) {
	c.writeMu.Lock()
	if c.closed.Load() {
		c.writeMu.Unlock()
		return 0, net.ErrClosed
	}

	chunk := append([]byte(nil), p...)
	c.pendingFrame = append(c.pendingFrame, chunk...)
	isFramePayload := len(c.pendingFrame) > 2
	blockCurrent := c.blockFirstFrame && !c.firstFrameSeen && isFramePayload
	if blockCurrent {
		c.firstFrameSeen = true
		close(c.firstFrameStarted)
		release := c.firstFrameRelease
		c.writeMu.Unlock()
		<-release
		c.writeMu.Lock()
		if c.closed.Load() {
			c.writeMu.Unlock()
			return 0, net.ErrClosed
		}
	}

	if isFramePayload {
		frame := append([]byte(nil), c.pendingFrame...)
		c.pendingFrame = nil
		c.writeMu.Unlock()
		c.writtenFrames <- frame
		return len(p), nil
	}

	c.writeMu.Unlock()
	return len(p), nil
}

func (c *scriptedConn) Close() error {
	if c.closed.Swap(true) {
		return nil
	}
	c.readMu.Lock()
	c.readCond.Broadcast()
	c.readMu.Unlock()
	c.writeMu.Lock()
	select {
	case <-c.firstFrameStarted:
	default:
		close(c.firstFrameStarted)
	}
	select {
	case <-c.firstFrameRelease:
	default:
		close(c.firstFrameRelease)
	}
	c.writeMu.Unlock()
	return nil
}

func (c *scriptedConn) LocalAddr() net.Addr               { return scriptedAddr("local") }
func (c *scriptedConn) RemoteAddr() net.Addr              { return scriptedAddr("remote") }
func (c *scriptedConn) SetDeadline(time.Time) error       { return nil }
func (c *scriptedConn) SetReadDeadline(time.Time) error   { return nil }
func (c *scriptedConn) SetWriteDeadline(time.Time) error  { return nil }
func (c *scriptedConn) enqueueReadPayload(payload []byte) { c.enqueueReadFrame(takeFrame(payload)) }
func (c *scriptedConn) enqueueReadFrame(frame []byte) {
	c.readMu.Lock()
	_, _ = c.readBuf.Write(frame)
	c.readCond.Broadcast()
	c.readMu.Unlock()
}

func (c *scriptedConn) waitFirstFrameStarted(t *testing.T) {
	t.Helper()
	select {
	case <-c.firstFrameStarted:
	case <-time.After(time.Second):
		t.Fatal("first frame did not start in time")
	}
}

func (c *scriptedConn) releaseFirstFrame() {
	select {
	case <-c.firstFrameRelease:
	default:
		close(c.firstFrameRelease)
	}
}

func (c *scriptedConn) readWrittenPayload(t *testing.T) []byte {
	t.Helper()
	select {
	case frame := <-c.writtenFrames:
		payload, err := ReadFrameInto(bytes.NewReader(frame), make([]byte, MaxPayloadSize))
		if err != nil {
			t.Fatalf("decode written frame: %v", err)
		}
		return append([]byte(nil), payload...)
	case <-time.After(time.Second):
		t.Fatal("written frame not observed in time")
		return nil
	}
}

func takeFrame(payload []byte) []byte {
	var frame bytes.Buffer
	if err := WriteFrame(&frame, payload); err != nil {
		panic(err)
	}
	return frame.Bytes()
}

type shortWriter struct {
	bytes.Buffer
	max int
}

func (w *shortWriter) Write(data []byte) (int, error) {
	if len(data) > w.max {
		data = data[:w.max]
	}
	return w.Buffer.Write(data)
}

type scriptedAddr string

func (a scriptedAddr) Network() string { return "scripted" }
func (a scriptedAddr) String() string  { return string(a) }

var _ net.Conn = (*scriptedConn)(nil)
