package transport

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"sync"

	"yumedisk/server/internal/nettrace"
)

const (
	// MaxPayloadSize is the actual payload bytes carried by one framed
	// transport packet.
	MaxPayloadSize = 65536
	MinPayloadSize = 1
)

var (
	ErrBufferTooSmall    = errors.New("frame buffer too small")
	ErrPayloadOutOfRange = errors.New("payload size out of range")
	ErrConnectionClosed  = errors.New("transport connection closed")
)

type Handler interface {
	HandlePayload(payload []byte) ([]byte, error)
}

type Runtime struct {
	conn    net.Conn
	handler Handler

	mu          sync.RWMutex
	writer      *PriorityWriter
	traceSource string
	traceConnID uint64
}

func NewRuntime(conn net.Conn, handler Handler) *Runtime {
	return &Runtime{
		conn:    conn,
		handler: handler,
		writer:  NewPriorityWriter(conn),
	}
}

func (r *Runtime) SetTraceContext(source string, connID uint64) {
	r.mu.Lock()
	r.traceSource = source
	r.traceConnID = connID
	r.mu.Unlock()
	r.writer.SetTraceContext(source, connID)
}

func (r *Runtime) Run() error {
	defer r.writer.Close()

	buffer := make([]byte, MaxPayloadSize)

	for {
		conn := r.currentConn()
		if conn == nil {
			return nil
		}
		payload, err := ReadFrameInto(conn, buffer)
		if err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}
		traceSource, traceConnID := r.traceContext()
		nettrace.ObservePayload(traceSource, "frame_received", traceConnID, "", "inbound", payload)
		nettrace.ObservePayload(traceSource, "handle_started", traceConnID, "", "inbound", payload)

		response, err := r.handler.HandlePayload(payload)
		nettrace.ObservePayload(traceSource, "handle_finished", traceConnID, "", "inbound", payload)
		if err != nil {
			return err
		}
		if response == nil {
			continue
		}
		nettrace.ObservePayload(traceSource, "response_generated", traceConnID, "", "outbound", response)

		if err := r.writer.WriteResponsePayload(response); err != nil {
			if errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}
	}
}

func (r *Runtime) Close() error {
	r.mu.Lock()
	conn := r.conn
	r.conn = nil
	r.mu.Unlock()
	r.writer.Close()
	if conn == nil {
		return nil
	}
	return conn.Close()
}

func (r *Runtime) WritePayload(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	traceSource, traceConnID := r.traceContext()
	nettrace.ObservePayload(traceSource, "frame_generated", traceConnID, "", "outbound", payload)
	return r.writer.WritePayload(payload)
}

func (r *Runtime) WriteUrgentControl(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	traceSource, traceConnID := r.traceContext()
	nettrace.ObservePayload(traceSource, "frame_generated", traceConnID, "", "outbound", payload)
	return r.writer.WriteUrgentControl(payload)
}

func (r *Runtime) currentConn() net.Conn {
	r.mu.RLock()
	conn := r.conn
	r.mu.RUnlock()
	return conn
}

func (r *Runtime) traceContext() (string, uint64) {
	r.mu.RLock()
	source := r.traceSource
	connID := r.traceConnID
	r.mu.RUnlock()
	if source == "" {
		source = "transport_runtime"
	}
	return source, connID
}

func ReadFrameInto(r io.Reader, buffer []byte) ([]byte, error) {
	var header [2]byte
	if _, err := io.ReadFull(r, header[:]); err != nil {
		return nil, err
	}

	payloadSize := int(binary.BigEndian.Uint16(header[:])) + 1
	if payloadSize < MinPayloadSize || payloadSize > MaxPayloadSize {
		return nil, fmt.Errorf("%w: %d", ErrPayloadOutOfRange, payloadSize)
	}
	if len(buffer) < payloadSize {
		return nil, ErrBufferTooSmall
	}

	payload := buffer[:payloadSize]
	if _, err := io.ReadFull(r, payload); err != nil {
		return nil, err
	}
	return payload, nil
}

func WriteFrame(w io.Writer, payload []byte) error {
	if len(payload) < MinPayloadSize || len(payload) > MaxPayloadSize {
		return fmt.Errorf("%w: %d", ErrPayloadOutOfRange, len(payload))
	}

	var header [2]byte
	binary.BigEndian.PutUint16(header[:], uint16(len(payload)-1))

	if _, err := w.Write(header[:]); err != nil {
		return err
	}
	if _, err := w.Write(payload); err != nil {
		return err
	}
	return nil
}
