package writer

import (
	"bytes"
	"context"
	"encoding/binary"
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
	normalQueueCapacity = 64
	// pausedSessionQueueCapacity bounds how many normal frames one paused
	// session may hold. A paused session cannot drain until SessionResume is
	// read, so the pause window deliberately allows more than the shared
	// normalQueueCapacity; overflowing this cap fails the connection instead
	// of blocking the connection's data workers on the queue condition.
	pausedSessionQueueCapacity = 1024
	urgentQueueCapacity        = 16
	heartbeatQueueCapacity     = 4
	urgentBurstLimit           = 8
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
	enqueuedAt time.Time
	sessionID  uint64
	// rawLen and version are set on read responses so a queued compressed
	// response can be decoded back to raw when the session renegotiates.
	rawLen  uint32
	version uint16
}

type PriorityWriter struct {
	conn         net.Conn
	writeTimeout time.Duration
	metrics      *writerMetrics

	mu                sync.Mutex
	ready             *sync.Cond
	done              chan struct{}
	heartbeat         []*writeRequest
	urgent            []*writeRequest
	normal            []*writeRequest
	urgentSinceNormal int
	pausedSessions    map[uint64]bool
	closed            bool
}

func NewPriorityWriter(conn net.Conn) *PriorityWriter {
	return NewPriorityWriterWithWriteTimeout(conn, 0)
}

func NewPriorityWriterWithWriteTimeout(conn net.Conn, writeTimeout time.Duration) *PriorityWriter {
	writer := &PriorityWriter{
		conn:           conn,
		writeTimeout:   writeTimeout,
		metrics:        &writerMetrics{},
		pausedSessions: make(map[uint64]bool),
		done:           make(chan struct{}),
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
	return w.WriteResponsePayloadWithMetaContext(ctx, payload, 0, 0)
}

// WriteResponsePayloadWithMetaContext carries the read request's raw length
// and the compact version used to encode the response. The writer keeps both
// so a queued response can be decoded back to raw before a version switch.
func (w *PriorityWriter) WriteResponsePayloadWithMetaContext(ctx context.Context, payload []byte, rawLen uint32, version uint16) error {
	if IsUrgentControlPayload(payload) {
		priority := priorityUrgent
		if IsHeartbeatControlPayload(payload) {
			priority = priorityHeartbeat
		}
		return w.enqueueContext(ctx, payload, priority)
	}
	return w.enqueueResponseContext(ctx, payload, rawLen, version)
}

func (w *PriorityWriter) Close() {
	w.failPending()
	// The writer owns the physical connection. Closing it here is required to
	// interrupt a WriteFrame that is currently blocked in the kernel or in a
	// test connection; queue wakeups alone cannot stop that write.
	_ = w.conn.Close()
}

func (w *PriorityWriter) enqueueResponseContext(ctx context.Context, payload []byte, rawLen uint32, version uint16) error {
	sessionID := readResponseSessionID(payload)
	return w.enqueueRequest(ctx, &writeRequest{
		payload:    append([]byte(nil), payload...),
		priority:   priorityNormal,
		enqueuedAt: time.Now(),
		sessionID:  sessionID,
		rawLen:     rawLen,
		version:    version,
	})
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
		queueLen, capacity, paused := w.queueState(priority, request.sessionID)
		if queueLen < capacity {
			switch priority {
			case priorityHeartbeat:
				w.heartbeat = append(w.heartbeat, request)
			case priorityUrgent:
				w.urgent = append(w.urgent, request)
			default:
				w.normal = append(w.normal, request)
			}
			w.ready.Broadcast()
			w.mu.Unlock()
			return nil
		}
		if paused {
			// A paused session's frames cannot leave the queue before
			// SessionResume is processed, so waiting for room here would park
			// every data worker on this condition variable while the resume
			// frame still needs a worker to be read. Fail fast instead: the
			// caller turns ErrOutputQueueFull into a bounded connection close.
			w.mu.Unlock()
			return ErrOutputQueueFull
		}
		w.ready.Wait()
	}
}

// RewriteReadResponseToRaw decodes a queued compressed read response and
// rebuilds it with code 0. Raw and solid-byte frames are returned unchanged
// as nil. Both the storer link writer and the gateway writer use this.
func RewriteReadResponseToRaw(payload []byte, rawLen uint32, version uint16) []byte {
	if len(payload) < proto.HeaderSize+proto.ReadResponseHeaderSize {
		return nil
	}
	body := payload[proto.HeaderSize:]
	code := body[0]
	if code == proto.CompressRaw || code == 255 {
		return nil
	}
	data, err := proto.ParseReadResponseBodyForVersion(body, rawLen, version)
	if err != nil {
		return nil
	}
	rewritten := make([]byte, proto.HeaderSize+proto.ReadResponseHeaderSize+len(data))
	copy(rewritten, payload[:proto.HeaderSize])
	rewritten[proto.HeaderSize] = proto.CompressRaw
	copy(rewritten[proto.HeaderSize+proto.ReadResponseHeaderSize:], data)
	return rewritten
}

func readResponseSessionID(payload []byte) uint64 {
	if len(payload) < proto.HeaderSize {
		return 0
	}
	return binary.BigEndian.Uint64(payload[16:24])
}

// SetSessionPaused holds every queued normal frame of one session. Frames of
// other sessions continue to drain.
func (w *PriorityWriter) SetSessionPaused(sessionID uint64, paused bool) {
	if sessionID == 0 {
		return
	}
	w.mu.Lock()
	if paused {
		w.pausedSessions[sessionID] = true
	} else {
		delete(w.pausedSessions, sessionID)
	}
	w.ready.Broadcast()
	w.mu.Unlock()
}

// RewriteSessionNormalFrames rewrites queued normal frames of one session.
// The callback returns nil to keep the frame unchanged. It runs while the
// queue lock is held, so it must not block or call back into the writer.
func (w *PriorityWriter) RewriteSessionNormalFrames(sessionID uint64, rewrite func(payload []byte, rawLen uint32, version uint16) []byte) int {
	w.mu.Lock()
	defer w.mu.Unlock()
	rewritten := 0
	for _, request := range w.normal {
		if request.sessionID != sessionID || request.rawLen == 0 {
			continue
		}
		if payload := rewrite(request.payload, request.rawLen, request.version); payload != nil {
			request.payload = payload
			request.version = 0
			rewritten++
		}
	}
	return rewritten
}

func (w *PriorityWriter) unpausedNormalIndexLocked() int {
	for index, request := range w.normal {
		if !w.pausedSessions[request.sessionID] {
			return index
		}
	}
	return -1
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
	queueLen, capacity, _ := w.queueState(priority, request.sessionID)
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

// queueState reports the usage and limit that govern whether one more frame of
// the given priority may be enqueued. Urgent lanes are connection-wide; normal
// frames are accounted per session because paused sessions have their own
// budget (see normalQueueStateLocked).
func (w *PriorityWriter) queueState(priority writePriority, sessionID uint64) (count, capacity int, paused bool) {
	switch priority {
	case priorityHeartbeat:
		return len(w.heartbeat), heartbeatQueueCapacity, false
	case priorityUrgent:
		return len(w.urgent), urgentQueueCapacity, false
	default:
		return w.normalQueueStateLocked(sessionID)
	}
}

// normalQueueStateLocked reports the normal output budget that applies to a
// frame of sessionID.
//
// A paused session's frames are counted only against that session, with
// pausedSessionQueueCapacity as the limit: they cannot drain until
// SessionResume arrives, so letting them consume the shared 64-slot budget
// would stall unpaused sessions and, worse, block the data workers whose
// reads are needed to deliver the resume. Unpaused frames are counted without
// paused sessions' frames, so the pause window imposes no backpressure on the
// rest of the connection. Once a paused session reaches its own cap, the
// caller must fail instead of waiting (see enqueueRequest).
func (w *PriorityWriter) normalQueueStateLocked(sessionID uint64) (count, capacity int, paused bool) {
	if w.pausedSessions[sessionID] {
		for _, request := range w.normal {
			if request.sessionID == sessionID {
				count++
			}
		}
		return count, pausedSessionQueueCapacity, true
	}
	for _, request := range w.normal {
		if !w.pausedSessions[request.sessionID] {
			count++
		}
	}
	return count, normalQueueCapacity, false
}

func (w *PriorityWriter) run() {
	for {
		request := w.nextRequest()
		if request == nil {
			return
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
			if len(w.normal) == 0 || w.urgentSinceNormal < urgentBurstLimit {
				request := w.urgent[0]
				w.urgent = w.urgent[1:]
				w.urgentSinceNormal++
				w.ready.Broadcast()
				return request
			}
		}
		if index := w.unpausedNormalIndexLocked(); index >= 0 {
			request := w.normal[index]
			w.normal = append(w.normal[:index], w.normal[index+1:]...)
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
	clear(w.pausedSessions)
	w.ready.Broadcast()
	close(w.done)
	w.mu.Unlock()
}
