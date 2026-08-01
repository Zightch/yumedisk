package transport

import (
	"errors"
	"net"
	"sync"
	"testing"
	"time"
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
