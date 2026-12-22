package writer

import (
	"bytes"
	"context"
	"errors"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
)

var (
	ErrOutputQueueFull  = errors.New("transport output queue full")
	ErrConnectionClosed = errors.New("transport connection closed")
)

const (
	normalQueueCapacity    = 64
	urgentQueueCapacity    = 16
	heartbeatQueueCapacity = 4
)

type writePriority uint8

const (
	priorityNormal writePriority = iota
	priorityUrgent
	priorityHeartbeat
)

type writeRequest struct {
	payload     []byte
	priority    writePriority
	enqueuedAt  time.Time
	cancelled   <-chan struct{}
	beforeWrite func() bool
}

type PriorityWriter struct {
	conn         net.Conn
	writeTimeout time.Duration
	metrics      *writerMetrics

	mu        sync.Mutex
	ready     *sync.Cond
	done      chan struct{}
	heartbeat []*writeRequest
	urgent    []*writeRequest
	normal    []*writeRequest
	closed    bool
}

func NewPriorityWriter(conn net.Conn) *PriorityWriter {
	return NewPriorityWriterWithWriteTimeout(conn, 0)
}

func NewPriorityWriterWithWriteTimeout(conn net.Conn, writeTimeout time.Duration) *PriorityWriter {
	writer := &PriorityWriter{
		conn:         conn,
		writeTimeout: writeTimeout,
		metrics:      &writerMetrics{},
		done:         make(chan struct{}),
	}
	writer.ready = sync.NewCond(&writer.mu)
	go writer.run()
	return writer
}

// Done is closed when the writer can no longer accept or send frames.
func (w *PriorityWriter) Done() <-chan struct{} {
	return w.done
}

// Snapshot returns the physical-writer counters for this connection.
func (w *PriorityWriter) Snapshot() MetricsSnapshot {
	return w.metrics.snapshot()
}

func (w *PriorityWriter) WritePayload(payload []byte) error {
	return w.enqueueCopy(payload, priorityNormal)
}

// TryWritePayload applies the normal output budget without waiting for space.
// It is intended for asynchronous notices whose caller must not become part
// of the connection's physical write backpressure path.
func (w *PriorityWriter) TryWritePayload(payload []byte) error {
	return w.tryEnqueue(payload, priorityNormal)
}

// DropQueuedNormalPayload removes matching normal frames that have not yet
// been selected for physical writing. The current frame is already detached
// from the queue and is therefore never interrupted or removed here.
func (w *PriorityWriter) DropQueuedNormalPayload(payload []byte) int {
	w.mu.Lock()
	defer w.mu.Unlock()

	kept := w.normal[:0]
	dropped := 0
	for _, request := range w.normal {
		if bytes.Equal(request.payload, payload) {
			dropped++
			continue
		}
		kept = append(kept, request)
	}
	for index := len(kept); index < len(w.normal); index++ {
		w.normal[index] = nil
	}
	w.normal = kept
	if dropped > 0 {
		w.ready.Broadcast()
	}
	return dropped
}

func priorityFor(payload []byte) writePriority {
	h, err := proto.ParseHeader(payload)
	if err != nil || !isUrgentControlHeader(h) {
		return priorityNormal
	}
	if h.OpCode == proto.OpConnHeartbeat || h.OpCode == proto.OpLinkHeartbeat {
		return priorityHeartbeat
	}
	return priorityUrgent
}

func (w *PriorityWriter) WriteUrgentControl(payload []byte) error {
	if err := ValidateUrgentControlPayload(payload); err != nil {
		return err
	}
	return w.enqueueCopy(payload, priorityFor(payload))
}

func (w *PriorityWriter) TryWriteUrgentControl(payload []byte) error {
	if err := ValidateUrgentControlPayload(payload); err != nil {
		return err
	}
	return w.tryEnqueue(payload, priorityFor(payload))
}

func (w *PriorityWriter) WriteResponsePayload(payload []byte) error {
	return w.enqueueCopy(payload, priorityFor(payload))
}

// Take transfers an independent frame to the writer. Callers must not modify
// the backing array after admission. Both Pause directions use normal FIFO.
func (w *PriorityWriter) Take(ctx context.Context, payload []byte, beforeWrite func() bool) error {
	return w.enqueueRequest(ctx, &writeRequest{payload: payload, priority: priorityFor(payload), enqueuedAt: time.Now(), beforeWrite: beforeWrite})
}

func (w *PriorityWriter) Close() {
	w.failPending()
	// The writer owns the physical connection. Closing it here is required to
	// interrupt a WriteFrame that is currently blocked in the kernel or in a
	// test connection; queue wakeups alone cannot stop that write.
	_ = w.conn.Close()
}

func (w *PriorityWriter) enqueueCopy(payload []byte, priority writePriority) error {
	return w.enqueueRequest(context.Background(), &writeRequest{
		payload:    append([]byte(nil), payload...),
		priority:   priority,
		enqueuedAt: time.Now(),
	})
}

func (w *PriorityWriter) enqueueRequest(ctx context.Context, request *writeRequest) error {
	priority := request.priority
	if request.beforeWrite == nil {
		request.cancelled = ctx.Done()
	}
	stopWake := context.AfterFunc(ctx, func() {
		w.mu.Lock()
		w.ready.Broadcast()
		w.mu.Unlock()
	})
	defer stopWake()

	w.mu.Lock()
	for {
		if err := ctx.Err(); err != nil {
			w.mu.Unlock()
			return err
		}
		if w.closed {
			w.mu.Unlock()
			return ErrConnectionClosed
		}
		queueLen, capacity := w.queueState(priority)
		if queueLen < capacity {
			w.appendRequest(request, priority)
			w.ready.Broadcast()
			w.mu.Unlock()
			return nil
		}
		w.ready.Wait()
	}
}

func (w *PriorityWriter) tryEnqueue(payload []byte, priority writePriority) error {
	request := &writeRequest{
		payload:    append([]byte(nil), payload...),
		priority:   priority,
		enqueuedAt: time.Now(),
	}

	w.mu.Lock()
	defer w.mu.Unlock()
	if w.closed {
		return ErrConnectionClosed
	}
	queueLen, capacity := w.queueState(priority)
	if queueLen >= capacity {
		return ErrOutputQueueFull
	}
	w.appendRequest(request, priority)
	w.ready.Broadcast()
	return nil
}

func (w *PriorityWriter) appendRequest(request *writeRequest, priority writePriority) {
	switch priority {
	case priorityHeartbeat:
		w.heartbeat = append(w.heartbeat, request)
	case priorityUrgent:
		w.urgent = append(w.urgent, request)
	default:
		w.normal = append(w.normal, request)
	}
}

func (w *PriorityWriter) queueState(priority writePriority) (int, int) {
	switch priority {
	case priorityHeartbeat:
		return len(w.heartbeat), heartbeatQueueCapacity
	case priorityUrgent:
		return len(w.urgent), urgentQueueCapacity
	default:
		return len(w.normal), normalQueueCapacity
	}
}

func (w *PriorityWriter) run() {
	for {
		request := w.nextRequest()
		if request == nil {
			return
		}
		select {
		case <-request.cancelled:
			continue
		default:
		}
		if request.beforeWrite != nil && !request.beforeWrite() {
			continue
		}
		isUrgent := request.priority != priorityNormal
		writeStartedAt := time.Now()
		if isUrgent {
			w.metrics.urgentWritesStarted.Add(1)
			atomicMaxDuration(&w.metrics.urgentQueueWaitMax, writeStartedAt.Sub(request.enqueuedAt))
		}
		if w.writeTimeout > 0 {
			if err := w.conn.SetWriteDeadline(time.Now().Add(w.writeTimeout)); err != nil {
				w.failPending()
				_ = w.conn.Close()
				return
			}
		}
		err := frame.WriteFrame(w.conn, request.payload)
		if w.writeTimeout > 0 {
			if clearErr := w.conn.SetWriteDeadline(time.Time{}); err == nil {
				err = clearErr
			}
		}
		if err != nil {
			w.failPending()
			_ = w.conn.Close()
			return
		}
		if isUrgent {
			w.metrics.urgentWritesCompleted.Add(1)
			atomicMaxDuration(&w.metrics.urgentWriteDurationMax, time.Now().Sub(writeStartedAt))
		}
	}
}

func (w *PriorityWriter) nextRequest() *writeRequest {
	w.mu.Lock()
	defer w.mu.Unlock()

	for !w.closed {
		switch {
		case len(w.heartbeat) > 0:
			return w.pop(&w.heartbeat)
		case len(w.urgent) > 0:
			return w.pop(&w.urgent)
		case len(w.normal) > 0:
			return w.pop(&w.normal)
		default:
			w.ready.Wait()
		}
	}
	return nil
}

// Detach the frame and its callbacks even if the backing array stays live.
func (w *PriorityWriter) pop(queue *[]*writeRequest) *writeRequest {
	items := *queue
	req := items[0]
	items[0] = nil
	*queue = items[1:]
	w.ready.Broadcast()
	return req
}

func (w *PriorityWriter) failPending() {
	w.mu.Lock()
	if w.closed {
		w.mu.Unlock()
		return
	}
	w.closed = true
	w.heartbeat = nil
	w.urgent = nil
	w.normal = nil

	w.ready.Broadcast()
	close(w.done)
	w.mu.Unlock()
}
