package transport

import (
	"bytes"
	"context"
	"errors"
	"net"
	"sync"
	"time"
)

var ErrOutputQueueFull = errors.New("transport output queue full")

const (
	normalQueueCapacity    = 64
	urgentQueueCapacity    = 16
	heartbeatQueueCapacity = 4
	urgentBurstLimit       = 8
)

type writePriority uint8

const (
	priorityNormal writePriority = iota
	priorityUrgent
	priorityHeartbeat
)

type writeRequest struct {
	payload    []byte
	priority   writePriority
	frameID    uint64
	enqueuedAt time.Time
}

type currentWrite struct {
	priority   writePriority
	payloadLen int
	written    int
	startedAt  time.Time
}

type PriorityWriter struct {
	conn         net.Conn
	writeTimeout time.Duration
	metrics      *writerMetrics
	trace        *traceRecorder
	ownsTrace    bool

	mu                sync.Mutex
	ready             *sync.Cond
	done              chan struct{}
	heartbeat         []*writeRequest
	urgent            []*writeRequest
	normal            []*writeRequest
	urgentSinceNormal int
	current           *currentWrite
	closed            bool
}

func NewPriorityWriter(conn net.Conn) *PriorityWriter {
	return newPriorityWriterWithTrace(conn, 0, newTraceRecorder("priority-writer"), true)
}

func NewPriorityWriterWithWriteTimeout(conn net.Conn, writeTimeout time.Duration) *PriorityWriter {
	return newPriorityWriterWithTrace(conn, writeTimeout, newTraceRecorder("priority-writer"), true)
}

func newPriorityWriterWithTrace(conn net.Conn, writeTimeout time.Duration, trace *traceRecorder, ownsTrace bool) *PriorityWriter {
	writer := &PriorityWriter{
		conn:         conn,
		writeTimeout: writeTimeout,
		metrics:      &writerMetrics{},
		trace:        trace,
		ownsTrace:    ownsTrace,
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

func (w *PriorityWriter) metricsSnapshot() priorityWriterMetricsSnapshot {
	return w.metrics.snapshot()
}

func (w *PriorityWriter) DebugSnapshot() PriorityWriterDebugSnapshot {
	now := time.Now()
	w.mu.Lock()
	defer w.mu.Unlock()

	snapshot := PriorityWriterDebugSnapshot{
		HeartbeatQueueLen:      len(w.heartbeat),
		UrgentQueueLen:         len(w.urgent),
		NormalQueueLen:         len(w.normal),
		HeartbeatOldestAge:     oldestWriteAge(w.heartbeat, now),
		UrgentOldestAge:        oldestWriteAge(w.urgent, now),
		NormalOldestAge:        oldestWriteAge(w.normal, now),
		UrgentWritesStarted:    w.metrics.urgentWritesStarted.Load(),
		UrgentWritesCompleted:  w.metrics.urgentWritesCompleted.Load(),
		UrgentQueueWaitMax:     time.Duration(w.metrics.urgentQueueWaitMax.Load()),
		UrgentWriteDurationMax: time.Duration(w.metrics.urgentWriteDurationMax.Load()),
	}
	if w.current != nil {
		snapshot.CurrentPriority = writePriorityName(w.current.priority)
		snapshot.CurrentPayloadBytes = w.current.payloadLen
		snapshot.CurrentWrittenBytes = w.current.written
		snapshot.CurrentFrameAge = now.Sub(w.current.startedAt)
	}
	snapshot.Trace = w.trace.snapshot()
	return snapshot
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
	return w.enqueueContext(ctx, payload, priorityNormal)
}

func (w *PriorityWriter) Close() {
	w.failPending()
	// The writer owns the physical connection. Closing it here is required to
	// interrupt a WriteFrame that is currently blocked in the kernel or in a
	// test connection; queue wakeups alone cannot stop that write.
	_ = w.conn.Close()
	if w.ownsTrace {
		w.trace.close()
	}
}

// RecordDropDebug flushes the writer's transport timeline before callers log
// the terminal snapshot.
func (w *PriorityWriter) RecordDropDebug() {
	w.trace.recordDropMarker()
	w.trace.flushForDrop(200 * time.Millisecond)
}

func (w *PriorityWriter) enqueueContext(ctx context.Context, payload []byte, priority writePriority) error {
	if ctx == nil {
		ctx = context.Background()
	}
	request := &writeRequest{
		payload:    append([]byte(nil), payload...),
		priority:   priority,
		frameID:    w.trace.nextFrameID(),
		enqueuedAt: time.Now(),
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
			switch priority {
			case priorityHeartbeat:
				w.heartbeat = append(w.heartbeat, request)
			case priorityUrgent:
				w.urgent = append(w.urgent, request)
			default:
				w.normal = append(w.normal, request)
			}
			w.trace.recordFrameQueued(request.payload, request.frameID, request.priority)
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
		frameID:    w.trace.nextFrameID(),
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
	w.trace.recordFrameQueued(request.payload, request.frameID, request.priority)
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
		isUrgent := request.priority != priorityNormal
		writeStartedAt := time.Now()
		w.mu.Lock()
		w.current = &currentWrite{
			priority:   request.priority,
			payloadLen: len(request.payload),
			startedAt:  writeStartedAt,
		}
		w.mu.Unlock()
		if isUrgent {
			w.metrics.urgentWritesStarted.Add(1)
			atomicMaxDuration(&w.metrics.urgentQueueWaitMax, writeStartedAt.Sub(request.enqueuedAt))
		}
		w.trace.recordFrame("frame_send_begin", request.payload, request.frameID, request.priority, writeStartedAt.Sub(request.enqueuedAt), true)
		if w.writeTimeout > 0 {
			if err := w.conn.SetWriteDeadline(time.Now().Add(w.writeTimeout)); err != nil {
				w.failPending()
				_ = w.conn.Close()
				return
			}
		}
		err := writeFrameWithProgress(w.conn, request.payload, func(written int) {
			w.mu.Lock()
			if w.current != nil {
				w.current.written += written
			}
			w.mu.Unlock()
		})
		if w.writeTimeout > 0 {
			if clearErr := w.conn.SetWriteDeadline(time.Time{}); err == nil {
				err = clearErr
			}
		}
		if err != nil {
			w.trace.recordFrame("frame_send_end", request.payload, request.frameID, request.priority, time.Since(writeStartedAt), false)
			w.mu.Lock()
			w.current = nil
			w.mu.Unlock()
			w.failPending()
			_ = w.conn.Close()
			return
		}
		w.trace.recordFrame("frame_send_end", request.payload, request.frameID, request.priority, time.Since(writeStartedAt), true)
		if isUrgent {
			w.metrics.urgentWritesCompleted.Add(1)
			atomicMaxDuration(&w.metrics.urgentWriteDurationMax, time.Now().Sub(writeStartedAt))
		}
		w.mu.Lock()
		w.current = nil
		w.mu.Unlock()
	}
}

func oldestWriteAge(queue []*writeRequest, now time.Time) time.Duration {
	if len(queue) == 0 {
		return 0
	}
	return now.Sub(queue[0].enqueuedAt)
}

func writePriorityName(priority writePriority) string {
	switch priority {
	case priorityHeartbeat:
		return "heartbeat"
	case priorityUrgent:
		return "urgent"
	default:
		return "normal"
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
			if len(w.normal) == 0 || w.urgentSinceNormal < urgentBurstLimit {
				request := w.urgent[0]
				w.urgent = w.urgent[1:]
				w.urgentSinceNormal++
				w.ready.Broadcast()
				return request
			}
		}
		if len(w.normal) > 0 {
			request := w.normal[0]
			w.normal = w.normal[1:]
			w.urgentSinceNormal = 0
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
