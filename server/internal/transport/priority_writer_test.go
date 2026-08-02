package transport

import (
	"bytes"
	"errors"
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/proto"
)

func TestPriorityWriterCloseInterruptsCurrentPhysicalWrite(t *testing.T) {
	conn := newBlockingWriteConn()
	writer := NewPriorityWriter(conn)

	if err := writer.WritePayload([]byte("blocked")); err != nil {
		t.Fatalf("enqueue payload: %v", err)
	}

	select {
	case <-conn.writeStarted:
	case <-time.After(time.Second):
		t.Fatal("physical write did not start")
	}

	writer.Close()
	select {
	case err := <-conn.writeDone:
		if !errors.Is(err, net.ErrClosed) {
			t.Fatalf("unexpected interrupted write error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("writer close did not interrupt the current physical write")
	}
}

func TestPriorityWriterTryWritePayloadDoesNotWaitForFullNormalQueue(t *testing.T) {
	conn := newScriptedConn(true)
	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("current")); err != nil {
		t.Fatalf("enqueue current payload: %v", err)
	}
	conn.waitFirstFrameStarted(t)
	for index := 0; index < normalQueueCapacity; index++ {
		if err := writer.WritePayload([]byte("queued")); err != nil {
			t.Fatalf("enqueue normal payload %d: %v", index, err)
		}
	}

	if err := writer.TryWritePayload([]byte("notice")); !errors.Is(err, ErrOutputQueueFull) {
		t.Fatalf("expected full normal queue, got %v", err)
	}
}

func TestPriorityWriterDropsOnlyQueuedMatchingNormalPayloads(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	dataChanged := proto.BuildNotice(proto.OpSessionDataChangedNotice, 7, nil)
	kept := []byte("normal-kept")
	if err := writer.WritePayload(dataChanged); err != nil {
		t.Fatalf("enqueue current data-changed notice: %v", err)
	}
	conn.waitFirstFrameStarted(t)
	if err := writer.WritePayload(dataChanged); err != nil {
		t.Fatalf("enqueue queued data-changed notice: %v", err)
	}
	if err := writer.WritePayload(kept); err != nil {
		t.Fatalf("enqueue kept normal payload: %v", err)
	}

	if dropped := writer.DropQueuedNormalPayload(dataChanged); dropped != 1 {
		t.Fatalf("unexpected dropped frame count: %d", dropped)
	}

	conn.releaseFirstFrame()
	if got := conn.readWrittenPayload(t); !bytes.Equal(got, dataChanged) {
		t.Fatalf("current frame was interrupted or changed: got=%v want=%v", got, dataChanged)
	}
	if got := conn.readWrittenPayload(t); !bytes.Equal(got, kept) {
		t.Fatalf("kept normal frame was not sent: got=%v want=%v", got, kept)
	}
	select {
	case frame := <-conn.writtenFrames:
		t.Fatalf("dropped data-changed frame was sent: %v", frame)
	case <-time.After(50 * time.Millisecond):
	}
}

func TestPriorityWriterAllowsNormalProgressDuringUrgentBurst(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("normal-current")); err != nil {
		t.Fatalf("enqueue current normal frame: %v", err)
	}
	conn.waitFirstFrameStarted(t)
	if err := writer.WritePayload([]byte("normal-after-burst")); err != nil {
		t.Fatalf("enqueue normal frame: %v", err)
	}
	for index := 0; index < urgentBurstLimit+1; index++ {
		if err := writer.WriteUrgentControl(buildPayload(proto.OpAuthStart, 0, 0, nil)); err != nil {
			t.Fatalf("enqueue urgent frame %d: %v", index, err)
		}
	}

	conn.releaseFirstFrame()
	if got := string(conn.readWrittenPayload(t)); got != "normal-current" {
		t.Fatalf("unexpected current frame: %q", got)
	}
	for index := 0; index < urgentBurstLimit; index++ {
		payload := conn.readWrittenPayload(t)
		header, err := proto.ParseHeader(payload)
		if err != nil {
			t.Fatalf("parse urgent frame %d: %v", index, err)
		}
		if header.OpCode != proto.OpAuthStart {
			t.Fatalf("unexpected urgent frame %d: %+v", index, header)
		}
	}
	if got := string(conn.readWrittenPayload(t)); got != "normal-after-burst" {
		t.Fatalf("normal frame did not get a fair turn: %q", got)
	}
	if payload := conn.readWrittenPayload(t); len(payload) < proto.HeaderSize {
		t.Fatal("remaining urgent frame was not written")
	}
}

func TestPriorityWriterDebugSnapshotKeepsCurrentFrameSeparateFromUrgentQueue(t *testing.T) {
	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("normal-current")); err != nil {
		t.Fatalf("enqueue current payload: %v", err)
	}
	conn.waitFirstFrameStarted(t)
	if err := writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, 0, 0, nil)); err != nil {
		t.Fatalf("enqueue urgent payload: %v", err)
	}
	time.Sleep(time.Millisecond)

	snapshot := writer.DebugSnapshot()
	if snapshot.CurrentPriority != "normal" || snapshot.CurrentPayloadBytes != len("normal-current") {
		t.Fatalf("current frame was not captured: %+v", snapshot)
	}
	if snapshot.HeartbeatQueueLen != 1 || snapshot.HeartbeatOldestAge <= 0 {
		t.Fatalf("urgent queue was not captured: %+v", snapshot)
	}
	if snapshot.CurrentWrittenBytes >= snapshot.CurrentPayloadBytes+2 {
		t.Fatalf("current write progress is invalid: %+v", snapshot)
	}
}

func TestPriorityWriterWriteDeadlineClosesBlockedFrame(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer clientConn.Close()

	writer := NewPriorityWriterWithWriteTimeout(serverConn, 20*time.Millisecond)
	if err := writer.WritePayload([]byte("blocked")); err != nil {
		t.Fatalf("enqueue payload: %v", err)
	}

	select {
	case <-writer.Done():
	case <-time.After(time.Second):
		t.Fatal("blocked physical write did not hit its deadline")
	}
}

type blockingWriteConn struct {
	writeStarted chan struct{}
	writeDone    chan error
	closeOnce    sync.Once
	closed       chan struct{}
}

func newBlockingWriteConn() *blockingWriteConn {
	return &blockingWriteConn{
		writeStarted: make(chan struct{}),
		writeDone:    make(chan error, 1),
		closed:       make(chan struct{}),
	}
}

func (c *blockingWriteConn) Read([]byte) (int, error) { return 0, net.ErrClosed }

func (c *blockingWriteConn) Write([]byte) (int, error) {
	select {
	case <-c.writeStarted:
	default:
		close(c.writeStarted)
	}
	<-c.closed
	c.writeDone <- net.ErrClosed
	return 0, net.ErrClosed
}

func (c *blockingWriteConn) Close() error {
	c.closeOnce.Do(func() { close(c.closed) })
	return nil
}

func (c *blockingWriteConn) LocalAddr() net.Addr              { return blockingWriteAddr("local") }
func (c *blockingWriteConn) RemoteAddr() net.Addr             { return blockingWriteAddr("remote") }
func (c *blockingWriteConn) SetDeadline(time.Time) error      { return nil }
func (c *blockingWriteConn) SetReadDeadline(time.Time) error  { return nil }
func (c *blockingWriteConn) SetWriteDeadline(time.Time) error { return nil }

type blockingWriteAddr string

func (a blockingWriteAddr) Network() string { return "blocking" }
func (a blockingWriteAddr) String() string  { return string(a) }

var _ net.Conn = (*blockingWriteConn)(nil)
