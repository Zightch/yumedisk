package transport

import (
	"errors"
	"net"
	"sync"

	"yumedisk/server/internal/nettrace"
)

const (
	normalQueueCapacity = 64
	urgentQueueCapacity = 16
)

type writePriority uint8

const (
	priorityNormal writePriority = iota
	priorityUrgent
)

type writeRequest struct {
	payload []byte
	done    chan error
}

type PriorityWriter struct {
	conn net.Conn

	mu          sync.Mutex
	ready       *sync.Cond
	urgent      []*writeRequest
	normal      []*writeRequest
	closed      bool
	traceSource string
	traceConnID uint64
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
	return w.enqueue(payload, priorityUrgent)
}

func (w *PriorityWriter) WriteResponsePayload(payload []byte) error {
	if IsUrgentControlPayload(payload) {
		return w.enqueue(payload, priorityUrgent)
	}
	return w.enqueue(payload, priorityNormal)
}

func (w *PriorityWriter) SetTraceContext(source string, connID uint64) {
	w.mu.Lock()
	w.traceSource = source
	w.traceConnID = connID
	w.mu.Unlock()
}

func (w *PriorityWriter) Close() {
	w.failPending(ErrConnectionClosed)
}

func (w *PriorityWriter) enqueue(payload []byte, priority writePriority) error {
	request := &writeRequest{
		payload: payload,
		done:    make(chan error, 1),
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
			case priorityUrgent:
				w.urgent = append(w.urgent, request)
			default:
				w.normal = append(w.normal, request)
			}
			traceSource, traceConnID := w.traceContextLocked()
			queueName := queueNameForPriority(priority)
			w.ready.Broadcast()
			w.mu.Unlock()
			nettrace.ObservePayload(
				traceSource,
				"queue_entered",
				traceConnID,
				queueName,
				"outbound",
				payload,
			)
			err := <-request.done
			if errors.Is(err, net.ErrClosed) {
				return ErrConnectionClosed
			}
			return err
		}
		w.ready.Wait()
	}
}

func (w *PriorityWriter) queueState(priority writePriority) (int, int) {
	switch priority {
	case priorityUrgent:
		return len(w.urgent), urgentQueueCapacity
	default:
		return len(w.normal), normalQueueCapacity
	}
}

func (w *PriorityWriter) run() {
	for {
		request, queueName, traceSource, traceConnID := w.nextRequest()
		if request == nil {
			return
		}
		nettrace.ObservePayload(
			traceSource,
			"send_started",
			traceConnID,
			queueName,
			"outbound",
			request.payload,
		)
		err := WriteFrame(w.conn, request.payload)
		if err == nil {
			nettrace.ObservePayload(
				traceSource,
				"send_finished",
				traceConnID,
				queueName,
				"outbound",
				request.payload,
			)
		}
		request.done <- err
		if err != nil {
			w.failPending(err)
			return
		}
	}
}

func (w *PriorityWriter) nextRequest() (*writeRequest, string, string, uint64) {
	w.mu.Lock()
	for {
		if len(w.urgent) > 0 {
			request := w.urgent[0]
			w.urgent = w.urgent[1:]
			traceSource, traceConnID := w.traceContextLocked()
			w.ready.Broadcast()
			w.mu.Unlock()
			nettrace.ObservePayload(
				traceSource,
				"frame_selected",
				traceConnID,
				"urgent",
				"outbound",
				request.payload,
			)
			return request, "urgent", traceSource, traceConnID
		}
		if len(w.normal) > 0 {
			request := w.normal[0]
			w.normal = w.normal[1:]
			traceSource, traceConnID := w.traceContextLocked()
			w.ready.Broadcast()
			w.mu.Unlock()
			nettrace.ObservePayload(
				traceSource,
				"frame_selected",
				traceConnID,
				"normal",
				"outbound",
				request.payload,
			)
			return request, "normal", traceSource, traceConnID
		}
		if w.closed {
			w.mu.Unlock()
			return nil, "", "", 0
		}
		w.ready.Wait()
	}
}

func (w *PriorityWriter) failPending(err error) {
	if err == nil {
		err = ErrConnectionClosed
	}

	w.mu.Lock()
	if w.closed {
		w.mu.Unlock()
		return
	}
	w.closed = true
	pending := make([]*writeRequest, 0, len(w.urgent)+len(w.normal))
	pending = append(pending, w.urgent...)
	pending = append(pending, w.normal...)
	w.urgent = nil
	w.normal = nil
	w.ready.Broadcast()
	w.mu.Unlock()

	for _, request := range pending {
		request.done <- err
	}
}

func (w *PriorityWriter) traceContextLocked() (string, uint64) {
	source := w.traceSource
	if source == "" {
		source = "transport_writer"
	}
	return source, w.traceConnID
}

func queueNameForPriority(priority writePriority) string {
	switch priority {
	case priorityUrgent:
		return "urgent"
	default:
		return "normal"
	}
}
