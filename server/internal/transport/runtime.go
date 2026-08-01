package transport

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"sync"

	"yumedisk/server/internal/proto"
)

const (
	// MaxPayloadSize is the actual payload bytes carried by one framed
	// transport packet.
	MaxPayloadSize = 65536
	MinPayloadSize = 1

	heartbeatLaneCapacity = 8
	lifecycleLaneCapacity = 16
	dataPipelineCapacity  = 1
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

	mu       sync.RWMutex
	writer   *PriorityWriter
	done     chan struct{}
	stopOnce sync.Once
	errMu    sync.Mutex
	err      error

	barrierMu     sync.Mutex
	closeBarriers map[uint64]chan struct{}
}

func NewRuntime(conn net.Conn, handler Handler) *Runtime {
	return &Runtime{
		conn:          conn,
		handler:       handler,
		writer:        NewPriorityWriter(conn),
		done:          make(chan struct{}),
		closeBarriers: make(map[uint64]chan struct{}),
	}
}

func (r *Runtime) Run() error {
	heartbeats := make(chan []byte, heartbeatLaneCapacity)
	lifecycle := make(chan []byte, lifecycleLaneCapacity)
	data := make(chan []byte, dataPipelineCapacity)

	go r.runLane(heartbeats)
	go r.runLifecycleLane(lifecycle)
	go r.runDataLane(data)

	buffer := make([]byte, MaxPayloadSize)

	for {
		conn := r.currentConn()
		if conn == nil {
			return nil
		}
		payload, err := ReadFrameInto(conn, buffer)
		if err != nil {
			if r.isStopped() {
				return r.terminalError()
			}
			if errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
				r.stop(nil)
				return r.terminalError()
			}
			r.stop(err)
			return err
		}

		frame := append([]byte(nil), payload...)
		if sessionID, ok := sessionCloseID(frame); ok {
			r.beginSessionClose(sessionID)
		}
		lane := classifyFrame(frame)
		var target chan []byte
		switch lane {
		case frameLaneHeartbeat:
			target = heartbeats
		case frameLaneData:
			target = data
		default:
			target = lifecycle
		}

		select {
		case target <- frame:
		case <-r.done:
			return r.terminalError()
		}
	}
}

func (r *Runtime) Close() error {
	r.stop(nil)
	return nil
}

func (r *Runtime) WritePayload(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	return r.writer.WritePayload(payload)
}

func (r *Runtime) WriteUrgentControl(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	return r.writer.WriteUrgentControl(payload)
}

func (r *Runtime) currentConn() net.Conn {
	r.mu.RLock()
	conn := r.conn
	r.mu.RUnlock()
	return conn
}

type frameLane uint8

const (
	frameLaneLifecycle frameLane = iota
	frameLaneHeartbeat
	frameLaneData
)

func classifyFrame(payload []byte) frameLane {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return frameLaneLifecycle
	}

	switch header.OpCode {
	case proto.OpConnHeartbeat, proto.OpLinkHeartbeat:
		return frameLaneHeartbeat
	case proto.OpReadAt, proto.OpWriteAt:
		return frameLaneData
	default:
		return frameLaneLifecycle
	}
}

func (r *Runtime) runLane(payloads <-chan []byte) {
	for {
		select {
		case <-r.done:
			return
		case payload := <-payloads:
			response, err := r.handler.HandlePayload(payload)
			if err != nil {
				r.stop(err)
				return
			}
			if response == nil {
				continue
			}
			if err := r.writer.WriteResponsePayload(response); err != nil {
				r.stop(err)
				return
			}
		}
	}
}

func (r *Runtime) runLifecycleLane(payloads <-chan []byte) {
	for {
		select {
		case <-r.done:
			return
		case payload := <-payloads:
			sessionID, isClose := sessionCloseID(payload)
			response, err := r.handler.HandlePayload(payload)
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil {
				if err := r.writer.WriteResponsePayload(response); err != nil {
					r.stop(err)
					return
				}
			}
			if isClose {
				r.finishSessionClose(sessionID)
			}
		}
	}
}

func (r *Runtime) runDataLane(payloads <-chan []byte) {
	for {
		select {
		case <-r.done:
			return
		case payload := <-payloads:
			if sessionID, ok := dataSessionID(payload); ok {
				if barrier := r.sessionCloseBarrier(sessionID); barrier != nil {
					select {
					case <-barrier:
					case <-r.done:
						return
					}
				}
			}
			response, err := r.handler.HandlePayload(payload)
			if err != nil {
				r.stop(err)
				return
			}
			if response == nil {
				continue
			}
			if err := r.writer.WriteResponsePayload(response); err != nil {
				r.stop(err)
				return
			}
		}
	}
}

func sessionCloseID(payload []byte) (uint64, bool) {
	header, err := proto.ParseHeader(payload)
	if err != nil || header.OpCode != proto.OpSessionCloseNotice || header.Flags != proto.FlagNotice {
		return 0, false
	}
	return header.SessionID, header.SessionID != 0
}

func dataSessionID(payload []byte) (uint64, bool) {
	header, err := proto.ParseHeader(payload)
	if err != nil || (header.OpCode != proto.OpReadAt && header.OpCode != proto.OpWriteAt) {
		return 0, false
	}
	return header.SessionID, header.SessionID != 0
}

func (r *Runtime) beginSessionClose(sessionID uint64) {
	r.barrierMu.Lock()
	if _, ok := r.closeBarriers[sessionID]; !ok {
		r.closeBarriers[sessionID] = make(chan struct{})
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) sessionCloseBarrier(sessionID uint64) <-chan struct{} {
	r.barrierMu.Lock()
	barrier := r.closeBarriers[sessionID]
	r.barrierMu.Unlock()
	return barrier
}

func (r *Runtime) finishSessionClose(sessionID uint64) {
	r.barrierMu.Lock()
	barrier, ok := r.closeBarriers[sessionID]
	if ok {
		delete(r.closeBarriers, sessionID)
	}
	r.barrierMu.Unlock()
	if ok {
		close(barrier)
	}
}

func (r *Runtime) isStopped() bool {
	select {
	case <-r.done:
		return true
	default:
		return false
	}
}

func (r *Runtime) stop(err error) {
	if err != nil {
		r.errMu.Lock()
		if r.err == nil {
			r.err = err
		}
		r.errMu.Unlock()
	}

	r.stopOnce.Do(func() {
		close(r.done)
		r.mu.Lock()
		conn := r.conn
		r.conn = nil
		r.mu.Unlock()
		r.writer.Close()
		if conn != nil {
			_ = conn.Close()
		}
	})
}

func (r *Runtime) terminalError() error {
	r.errMu.Lock()
	err := r.err
	r.errMu.Unlock()
	return err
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
