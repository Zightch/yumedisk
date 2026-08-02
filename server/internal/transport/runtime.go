package transport

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/proto"
)

const (
	// MaxPayloadSize is the actual payload bytes carried by one framed
	// transport packet.
	MaxPayloadSize = 65536
	MinPayloadSize = 1

	heartbeatLaneCapacity = 8
	lifecycleLaneCapacity = 16
	dataPipelineCapacity  = 8
	dataWorkerCapacity    = 2
)

var (
	ErrBufferTooSmall    = errors.New("frame buffer too small")
	ErrPayloadOutOfRange = errors.New("payload size out of range")
	ErrConnectionClosed  = errors.New("transport connection closed")
)

type Handler interface {
	HandlePayload(payload []byte) ([]byte, error)
}

// ContextHandler is optional. It lets a data handler observe connection
// shutdown without changing the synchronous control-handler contract.
type ContextHandler interface {
	HandlePayloadContext(ctx context.Context, payload []byte) ([]byte, error)
}

// FrameHandler is an optional fast path for production handlers. The legacy
// Handler interface remains available for small protocol-owning test handlers.
type FrameHandler interface {
	HandleFrame(frame Frame) ([]byte, error)
}

type ContextFrameHandler interface {
	HandleFrameContext(ctx context.Context, frame Frame) ([]byte, error)
}

type Runtime struct {
	conn    net.Conn
	handler Handler
	profile ConnectionProfile
	ctx     context.Context
	cancel  context.CancelFunc

	mu       sync.RWMutex
	writer   *PriorityWriter
	metrics  *runtimeMetrics
	debug    *runtimeDebugState
	done     chan struct{}
	stopOnce sync.Once
	errMu    sync.Mutex
	err      error

	barrierMu     sync.Mutex
	closeBarriers map[uint64]*sessionCloseState
}

type sessionCloseState struct {
	done   chan struct{}
	closed bool
}

func NewRuntime(conn net.Conn, handler Handler) *Runtime {
	return NewRuntimeWithProfile(conn, handler, GenericProfile, 0)
}

func NewRuntimeWithWriteTimeout(conn net.Conn, handler Handler, writeTimeout time.Duration) *Runtime {
	return NewRuntimeWithProfile(conn, handler, GenericProfile, writeTimeout)
}

func NewRuntimeWithProfile(
	conn net.Conn,
	handler Handler,
	profile ConnectionProfile,
	writeTimeout time.Duration,
) *Runtime {
	ctx, cancel := context.WithCancel(context.Background())
	return &Runtime{
		conn:          conn,
		handler:       handler,
		profile:       profile,
		ctx:           ctx,
		cancel:        cancel,
		writer:        NewPriorityWriterWithWriteTimeout(conn, writeTimeout),
		metrics:       &runtimeMetrics{},
		debug:         newRuntimeDebugState(),
		done:          make(chan struct{}),
		closeBarriers: make(map[uint64]*sessionCloseState),
	}
}

func (r *Runtime) Metrics() RuntimeMetricsSnapshot {
	return r.metrics.snapshot(r.writer.metricsSnapshot())
}

func (r *Runtime) DebugSnapshot() RuntimeDebugSnapshot {
	now := time.Now()
	fields := r.debug.snapshot(now)
	return RuntimeDebugSnapshot{
		CapturedAt:              now,
		ReaderPhase:             fields.ReaderPhase,
		ReaderPhaseAge:          fields.ReaderPhaseAge,
		HeartbeatQueueLen:       fields.HeartbeatQueueLen,
		LifecycleQueueLen:       fields.LifecycleQueueLen,
		DataIngressQueueLen:     fields.DataIngressQueueLen,
		DataIngressQueueCap:     fields.DataIngressQueueCap,
		DataSlotsUsed:           fields.DataSlotsUsed,
		DataSlotsCap:            fields.DataSlotsCap,
		DataPending:             fields.DataPending,
		DataActive:              fields.DataActive,
		DataOldestPendingAge:    fields.DataOldestPendingAge,
		DataOldestActiveAge:     fields.DataOldestActiveAge,
		DataOldestPendingOpCode: fields.DataOldestPendingOpCode,
		DataOldestPendingID:     fields.DataOldestPendingID,
		DataOldestPendingOffset: fields.DataOldestPendingOffset,
		DataOldestPendingLength: fields.DataOldestPendingLength,
		DataOldestActiveOpCode:  fields.DataOldestActiveOpCode,
		DataOldestActiveID:      fields.DataOldestActiveID,
		DataOldestActiveOffset:  fields.DataOldestActiveOffset,
		DataOldestActiveLength:  fields.DataOldestActiveLength,
		CurrentControlOpCode:    fields.CurrentControlOpCode,
		CurrentControlRequestID: fields.CurrentControlRequestID,
		CurrentControlAge:       fields.CurrentControlAge,
		Writer:                  r.writer.DebugSnapshot(),
		Metrics:                 r.Metrics(),
	}
}

func (r *Runtime) Run() error {
	heartbeats := make(chan controlFrame, heartbeatLaneCapacity)
	lifecycle := make(chan controlFrame, lifecycleLaneCapacity)
	data := make(chan dataIngress, dataPipelineCapacity)
	dataSlots := make(chan struct{}, dataPipelineCapacity)
	dataCompletions := make(chan *dataTask, dataWorkerCapacity)
	dataWorkerOne := make(chan *dataTask, 1)
	dataWorkerTwo := make(chan *dataTask, 1)

	go r.runLane(heartbeats)
	go r.runLifecycleLane(lifecycle)
	go r.runDataScheduler(data, dataSlots, dataCompletions, dataWorkerOne, dataWorkerTwo)
	go r.runDataWorker(dataWorkerOne, dataCompletions)
	go r.runDataWorker(dataWorkerTwo, dataCompletions)

	buffer := make([]byte, MaxPayloadSize)
	r.debug.setDataSlots(0, dataPipelineCapacity)
	r.debug.setQueues(0, 0, 0, dataPipelineCapacity)

	for {
		r.debug.setReaderPhase("read_socket")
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
		classified, err := ClassifyFrame(frame, r.profile)
		if err != nil {
			r.stop(err)
			return err
		}
		if classified.ResponseStatus != 0 {
			if err := r.writer.WriteResponsePayload(proto.BuildErrorResponse(
				classified.Frame.Header,
				classified.ResponseStatus,
			)); err != nil {
				r.stop(err)
				return err
			}
			continue
		}
		if classified.Frame.Header.OpCode == proto.OpSessionCloseNotice &&
			classified.Frame.Header.Flags == proto.FlagNotice {
			r.beginSessionClose(classified.Frame.Header.SessionID)
		}
		lane := classified.Lane
		var target chan controlFrame
		switch lane {
		case FrameLaneHeartbeat:
			target = heartbeats
		case FrameLaneLifecycle:
			target = lifecycle
		}
		if lane == FrameLaneData {
			r.debug.setReaderPhase("wait_data_slot")
			select {
			case dataSlots <- struct{}{}:
				r.debug.setDataSlots(len(dataSlots), cap(dataSlots))
			case <-r.done:
				return r.terminalError()
			}
			debugID := r.debug.admitData(classified.Frame)
			select {
			case data <- dataIngress{
				frame:               classified.Frame,
				debugID:             debugID,
				admittedBeforeClose: !r.sessionCloseStarted(classified.Frame.Header.SessionID),
			}:
				r.debug.setQueues(len(heartbeats), len(lifecycle), len(data), cap(data))
			case <-r.done:
				r.debug.finishData(debugID)
				<-dataSlots
				r.debug.setDataSlots(len(dataSlots), cap(dataSlots))
				return r.terminalError()
			}
			continue
		}

		r.metrics.observeControlRead()
		control := controlFrame{frame: classified.Frame, readAt: time.Now()}
		r.debug.setReaderPhase("wait_control_lane")
		select {
		case target <- control:
			r.debug.setQueues(len(heartbeats), len(lifecycle), len(data), cap(data))
		case <-r.done:
			return r.terminalError()
		}
	}
}

type controlFrame struct {
	frame  Frame
	readAt time.Time
}

type dataIngress struct {
	frame               Frame
	debugID             uint64
	admittedBeforeClose bool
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

func (r *Runtime) TryWritePayload(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	return r.writer.TryWritePayload(payload)
}

func (r *Runtime) DropQueuedNormalPayload(payload []byte) int {
	return r.writer.DropQueuedNormalPayload(payload)
}

func (r *Runtime) WriteUrgentControl(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	return r.writer.WriteUrgentControl(payload)
}

func (r *Runtime) TryWriteUrgentControl(payload []byte) error {
	if r.currentConn() == nil {
		return ErrConnectionClosed
	}
	return r.writer.TryWriteUrgentControl(payload)
}

func (r *Runtime) currentConn() net.Conn {
	r.mu.RLock()
	conn := r.conn
	r.mu.RUnlock()
	return conn
}

func (r *Runtime) runLane(payloads <-chan controlFrame) {
	for {
		select {
		case <-r.done:
			return
		case frame := <-payloads:
			r.debug.setControlQueueLen(len(payloads), false)
			r.debug.setCurrentControl(frame)
			r.metrics.observeControlHandlerStart(frame.readAt, time.Now())
			response, err := r.handleFrame(frame.frame)
			r.debug.clearCurrentControl()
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
			if IsUrgentControlPayload(response) {
				r.metrics.observeControlResponseEnqueued(frame.readAt, time.Now())
			}
		}
	}
}

func (r *Runtime) runLifecycleLane(payloads <-chan controlFrame) {
	for {
		select {
		case <-r.done:
			return
		case frame := <-payloads:
			r.debug.setControlQueueLen(len(payloads), true)
			r.debug.setCurrentControl(frame)
			r.metrics.observeControlHandlerStart(frame.readAt, time.Now())
			sessionID, isClose := frame.frame.Header.SessionID, frame.frame.Header.OpCode == proto.OpSessionCloseNotice && frame.frame.Header.Flags == proto.FlagNotice
			response, err := r.handleFrame(frame.frame)
			r.debug.clearCurrentControl()
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil {
				if err := r.writer.WriteResponsePayload(response); err != nil {
					r.stop(err)
					return
				}
				if IsUrgentControlPayload(response) {
					r.metrics.observeControlResponseEnqueued(frame.readAt, time.Now())
				}
			}
			if isClose {
				r.finishSessionClose(sessionID)
			}
		}
	}
}

type dataTask struct {
	frame               Frame
	sessionID           uint64
	opCode              uint8
	workerID            uint8
	debugID             uint64
	admittedBeforeClose bool
}

type dataSessionQueue struct {
	pending     []*dataTask
	activeReads int
	activeWrite bool
}

func (r *Runtime) runDataScheduler(
	payloads <-chan dataIngress,
	slots chan struct{},
	completions <-chan *dataTask,
	workerOne chan<- *dataTask,
	workerTwo chan<- *dataTask,
) {
	queues := make(map[uint64]*dataSessionQueue)
	workerOneBusy := false
	workerTwoBusy := false
	for {
		for r.dispatchDataTask(queues, workerOne, workerTwo, &workerOneBusy, &workerTwoBusy) {
		}

		select {
		case <-r.done:
			return
		case ingress := <-payloads:
			header := ingress.frame.Header
			queue := queues[header.SessionID]
			if queue == nil {
				queue = &dataSessionQueue{}
				queues[header.SessionID] = queue
			}
			queue.pending = append(queue.pending, &dataTask{
				frame:               ingress.frame,
				sessionID:           header.SessionID,
				opCode:              header.OpCode,
				debugID:             ingress.debugID,
				admittedBeforeClose: ingress.admittedBeforeClose,
			})
			r.debug.setDataIngress(len(payloads), cap(payloads))
		case task := <-completions:
			switch task.workerID {
			case 1:
				workerOneBusy = false
			case 2:
				workerTwoBusy = false
			default:
				r.stop(errors.New("data scheduler worker accounting mismatch"))
				return
			}
			queue := queues[task.sessionID]
			if queue == nil {
				continue
			}
			switch task.opCode {
			case proto.OpReadAt:
				if queue.activeReads > 0 {
					queue.activeReads--
				}
			case proto.OpWriteAt:
				queue.activeWrite = false
			}
			select {
			case <-slots:
				r.debug.setDataSlots(len(slots), cap(slots))
			default:
				r.stop(errors.New("data scheduler slot accounting mismatch"))
				return
			}
			if len(queue.pending) == 0 && queue.activeReads == 0 && !queue.activeWrite {
				delete(queues, task.sessionID)
			}
		}
	}
}

func (r *Runtime) dispatchDataTask(
	queues map[uint64]*dataSessionQueue,
	workerOne chan<- *dataTask,
	workerTwo chan<- *dataTask,
	workerOneBusy *bool,
	workerTwoBusy *bool,
) bool {
	for _, queue := range queues {
		if len(queue.pending) == 0 {
			continue
		}
		task := queue.pending[0]
		if task.opCode == proto.OpReadAt && queue.activeWrite {
			continue
		}
		if task.opCode == proto.OpWriteAt && (queue.activeWrite || queue.activeReads != 0) {
			continue
		}
		if task.opCode != proto.OpReadAt && task.opCode != proto.OpWriteAt {
			r.stop(errors.New("data scheduler received non-data opcode"))
			return false
		}

		if !*workerOneBusy {
			task.workerID = 1
			workerOne <- task
			*workerOneBusy = true
		} else if !*workerTwoBusy {
			task.workerID = 2
			workerTwo <- task
			*workerTwoBusy = true
		} else {
			continue
		}

		queue.pending = queue.pending[1:]
		r.debug.startData(task.debugID)
		if task.opCode == proto.OpReadAt {
			queue.activeReads++
		} else {
			queue.activeWrite = true
		}
		return true
	}
	return false
}

func (r *Runtime) runDataWorker(tasks <-chan *dataTask, completions chan<- *dataTask) {
	for {
		select {
		case <-r.done:
			return
		case task := <-tasks:
			if barrier := r.sessionCloseBarrier(task.sessionID); barrier != nil {
				select {
				case <-barrier:
				case <-r.done:
					return
				}
			}
			response, err := r.handleDataPayload(task.frame)
			if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
				return
			}
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil && !r.isStopped() &&
				!(task.admittedBeforeClose && r.sessionClosed(task.sessionID)) {
				if err := r.writer.WriteResponsePayload(response); err != nil {
					r.stop(err)
					return
				}
			}
			select {
			case completions <- task:
				r.debug.finishData(task.debugID)
			case <-r.done:
				return
			}
		}
	}
}

func (r *Runtime) beginSessionClose(sessionID uint64) {
	if sessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	if _, ok := r.closeBarriers[sessionID]; !ok {
		r.closeBarriers[sessionID] = &sessionCloseState{done: make(chan struct{})}
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) sessionCloseBarrier(sessionID uint64) <-chan struct{} {
	r.barrierMu.Lock()
	state := r.closeBarriers[sessionID]
	r.barrierMu.Unlock()
	if state == nil {
		return nil
	}
	return state.done
}

func (r *Runtime) sessionCloseStarted(sessionID uint64) bool {
	r.barrierMu.Lock()
	_, started := r.closeBarriers[sessionID]
	r.barrierMu.Unlock()
	return started
}

func (r *Runtime) sessionClosed(sessionID uint64) bool {
	r.barrierMu.Lock()
	state := r.closeBarriers[sessionID]
	closed := state != nil && state.closed
	r.barrierMu.Unlock()
	return closed
}

func (r *Runtime) finishSessionClose(sessionID uint64) {
	r.barrierMu.Lock()
	state, ok := r.closeBarriers[sessionID]
	if ok && !state.closed {
		state.closed = true
		close(state.done)
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) handleFrame(frame Frame) ([]byte, error) {
	if handler, ok := r.handler.(FrameHandler); ok {
		return handler.HandleFrame(frame)
	}
	return r.handler.HandlePayload(frame.Payload)
}

func (r *Runtime) handleDataPayload(frame Frame) ([]byte, error) {
	if handler, ok := r.handler.(ContextFrameHandler); ok {
		return handler.HandleFrameContext(r.ctx, frame)
	}
	if handler, ok := r.handler.(ContextHandler); ok {
		return handler.HandlePayloadContext(r.ctx, frame.Payload)
	}
	if handler, ok := r.handler.(FrameHandler); ok {
		return handler.HandleFrame(frame)
	}
	return r.handler.HandlePayload(frame.Payload)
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
		r.cancel()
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
	return writeFrameWithProgress(w, payload, nil)
}

func writeFrameWithProgress(w io.Writer, payload []byte, progress func(int)) error {
	if len(payload) < MinPayloadSize || len(payload) > MaxPayloadSize {
		return fmt.Errorf("%w: %d", ErrPayloadOutOfRange, len(payload))
	}

	var header [2]byte
	binary.BigEndian.PutUint16(header[:], uint16(len(payload)-1))

	if err := writeFullWithProgress(w, header[:], progress); err != nil {
		return err
	}
	if err := writeFullWithProgress(w, payload, progress); err != nil {
		return err
	}
	return nil
}

func writeFull(w io.Writer, data []byte) error {
	return writeFullWithProgress(w, data, nil)
}

func writeFullWithProgress(w io.Writer, data []byte, progress func(int)) error {
	for len(data) > 0 {
		written, err := w.Write(data)
		if written < 0 || written > len(data) {
			return fmt.Errorf("invalid write count %d", written)
		}
		data = data[written:]
		if progress != nil && written > 0 {
			progress(written)
		}
		if err != nil {
			return err
		}
		if written == 0 {
			return io.ErrShortWrite
		}
	}
	return nil
}
