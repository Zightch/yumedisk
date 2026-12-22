package sessionio

import (
	"bytes"
	"context"
	"errors"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

type stubHandler struct {
	mu        sync.Mutex
	payloads  [][]byte
	responses [][]byte
	err       error
}

func (h *stubHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	h.mu.Lock()
	defer h.mu.Unlock()

	copied := make([]byte, len(frame.Payload))
	copy(copied, frame.Payload)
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

func (h *blockingLifecycleHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *pipelineHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *parallelReadHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

type closingSessionHandler struct {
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

func (h *cancellableDataHandler) HandleFrame(ctx context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *closeDiscardHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *bandwidthHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *orderedWriteHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *writeReadBarrierHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *closingSessionHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header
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

func (h *closingSessionHandler) releaseRead() {
	h.releaseReadOnce.Do(func() { close(h.releaseFirstRead) })
}

func (h *closingSessionHandler) releaseCloseHandler() {
	h.releaseCloseOnce.Do(func() { close(h.releaseClose) })
}

func (h *blockingHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	header := frame.Header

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
			return 0, writer.ErrConnectionClosed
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
	isFramePayload := len(c.pendingFrame) > 4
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
	case written := <-c.writtenFrames:
		payload, err := frame.ReadFrameInto(bytes.NewReader(written), make([]byte, frame.MaxPayloadSize))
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
	var buffer bytes.Buffer
	if err := frame.WriteFrame(&buffer, payload); err != nil {
		panic(err)
	}
	return buffer.Bytes()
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
