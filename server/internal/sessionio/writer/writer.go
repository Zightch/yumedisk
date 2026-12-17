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
	return w.enqueueContext(context.Background(), payload, priorityNormal)
}

func (w *PriorityWriter) WritePayloadContext(ctx context.Context, payload []byte) error {
	return w.enqueueContext(ctx, payload, priorityNormal)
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

func (w *PriorityWriter) WriteUrgentControl(payload []byte) error {
	if err := ValidateUrgentControlPayload(payload); err != nil {
		return err
	}
	priority := priorityUrgent
	if IsHeartbeatControlPayload(payload) {
		priority = priorityHeartbeat
	}
	return w.enqueueContext(context.Background(), payload, priority)
}

func (w *PriorityWriter) WriteUrgentControlContext(ctx context.Context, payload []byte) error {
	if err := ValidateUrgentControlPayload(payload); err != nil {
		return err
	}
	priority := priorityUrgent
	if IsHeartbeatControlPayload(payload) {
		priority = priorityHeartbeat
	}
	return w.enqueueContext(ctx, payload, priority)
}

func (w *PriorityWriter) TryWriteUrgentControl(payload []byte) error {
	if err := ValidateUrgentControlPayload(payload); err != nil {
		return err
	}
	priority := priorityUrgent
	if IsHeartbeatControlPayload(payload) {
		priority = priorityHeartbeat
	}
	return w.tryEnqueue(payload, priority)
}

func (w *PriorityWriter) WriteResponsePayload(payload []byte) error {
	return w.WriteResponsePayloadContext(context.Background(), payload)
}

func (w *PriorityWriter) WriteResponsePayloadContext(ctx context.Context, payload []byte) error {
	if IsUrgentControlPayload(payload) {
		priority := priorityUrgent
		if IsHeartbeatControlPayload(payload) {
			priority = priorityHeartbeat
		}
		return w.enqueueContext(ctx, payload, priority)
	}
	return w.WritePayloadContext(ctx, payload)
}

// Commit session state at the ordered send boundary. A cancelled session
// can still retract its queued acknowledgement before it goes on the wire.
func (w *PriorityWriter) WriteSessionControl(ctx context.Context, payload []byte, commit func() bool) error {
	priority := priorityUrgent
	if payload[2] == proto.OpSessionPause {
		priority = priorityNormal
	}
	return w.enqueueRequest(ctx, &writeRequest{payload: payload, priority: priority, enqueuedAt: time.Now(), beforeWrite: commit})
}

func (w *PriorityWriter) Close() {
	w.failPending()
	// The writer owns the physical connection. Closing it here is required to
	// interrupt a WriteFrame that is currently blocked in the kernel or in a
	// test connection; queue wakeups alone cannot stop that write.
	_ = w.conn.Close()
}

func (w *PriorityWriter) enqueueContext(ctx context.Context, payload []byte, priority writePriority) error {
	if ctx == nil {
		ctx = context.Background()
	}
	return w.enqueueRequest(ctx, &writeRequest{
		payload:    append([]byte(nil), payload...),
		priority:   priority,
		enqueuedAt: time.Now(),
	})
}

func (w *PriorityWriter) enqueueRequest(ctx context.Context, request *writeRequest) error {
	priority := request.priority
	request.cancelled = ctx.Done()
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

	for {
		if len(w.heartbeat) > 0 {
			request := w.heartbeat[0]
			w.heartbeat = w.heartbeat[1:]
			w.ready.Broadcast()
			return request
		}
		if len(w.urgent) > 0 {
			request := w.urgent[0]
			w.urgent = w.urgent[1:]
			w.ready.Broadcast()
			return request
		}
		if len(w.normal) > 0 {
			request := w.normal[0]
			w.normal = w.normal[1:]
			w.ready.Broadcast()
			return request
		}
		if w.closed {
			return nil
		}
		w.ready.Wait()
	}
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
