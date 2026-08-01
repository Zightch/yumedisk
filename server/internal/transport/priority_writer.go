package transport

import (
	"net"
	"sync"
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
	payload []byte
}

type PriorityWriter struct {
	conn net.Conn

	mu        sync.Mutex
	ready     *sync.Cond
	heartbeat []*writeRequest
	urgent    []*writeRequest
	normal    []*writeRequest
	closed    bool
}

func NewPriorityWriter(conn net.Conn) *PriorityWriter {
	writer := &PriorityWriter{conn: conn}
	writer.ready = sync.NewCond(&writer.mu)
	go writer.run()
	return writer
}

func (w *PriorityWriter) WritePayload(payload []byte) error {
	return w.enqueue(payload, priorityNormal)
}

func (w *PriorityWriter) WriteUrgentControl(payload []byte) error {
	if err := ValidateUrgentControlPayload(payload); err != nil {
		return err
	}
	priority := priorityUrgent
	if IsHeartbeatControlPayload(payload) {
		priority = priorityHeartbeat
	}
	return w.enqueue(payload, priority)
}

func (w *PriorityWriter) WriteResponsePayload(payload []byte) error {
	if IsUrgentControlPayload(payload) {
		priority := priorityUrgent
		if IsHeartbeatControlPayload(payload) {
			priority = priorityHeartbeat
		}
		return w.enqueue(payload, priority)
	}
	return w.enqueue(payload, priorityNormal)
}

func (w *PriorityWriter) Close() {
	w.failPending()
}

func (w *PriorityWriter) enqueue(payload []byte, priority writePriority) error {
	request := &writeRequest{
		payload: append([]byte(nil), payload...),
	}

	w.mu.Lock()
	for {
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
			w.ready.Broadcast()
			w.mu.Unlock()
			return nil
		}
		w.ready.Wait()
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
		err := WriteFrame(w.conn, request.payload)
		if err != nil {
			w.failPending()
			_ = w.conn.Close()
			return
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
	w.mu.Unlock()
}
