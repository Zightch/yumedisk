package writer

import (
	"bytes"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
)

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

func (c *scriptedConn) LocalAddr() net.Addr              { return scriptedAddr("local") }
func (c *scriptedConn) RemoteAddr() net.Addr             { return scriptedAddr("remote") }
func (c *scriptedConn) SetDeadline(time.Time) error      { return nil }
func (c *scriptedConn) SetReadDeadline(time.Time) error  { return nil }
func (c *scriptedConn) SetWriteDeadline(time.Time) error { return nil }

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

type scriptedAddr string

func (a scriptedAddr) Network() string { return "scripted" }
func (a scriptedAddr) String() string  { return string(a) }

var _ net.Conn = (*scriptedConn)(nil)
