package transport

import (
	"errors"
	"net"
	"sync"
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

	mu     sync.Mutex
	ready  *sync.Cond
	urgent []*writeRequest
	normal []*writeRequest
	closed bool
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
			w.ready.Broadcast()
			w.mu.Unlock()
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
		request := w.nextRequest()
		if request == nil {
			return
		}
		err := WriteFrame(w.conn, request.payload)
		request.done <- err
		if err != nil {
			w.failPending(err)
			return
		}
	}
}

func (w *PriorityWriter) nextRequest() *writeRequest {
	w.mu.Lock()
	defer w.mu.Unlock()

	for {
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
