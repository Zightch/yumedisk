package sessionio

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
)

const (
	heartbeatLaneCapacity = 8
	lifecycleLaneCapacity = 16
	dataPipelineCapacity  = 64
	// 每连接的并发数据请求上限。读之间可以完全并行；同一 session 的写仍然
	// 串行，并且写要等本 session 已准入的读排空（见 dispatchDataTask），
	// 所以放大的是读的窗口，不是写的顺序语义。窗口只有 2 时，单连接上
	// 同时在取数据的请求最多两个，客户端再大的队列深度也只能排队。
	dataWorkerCapacity = 8
)

var (
	ErrConnectionClosed = errors.New("transport connection closed")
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
	done     chan struct{}
	stopOnce sync.Once
	errMu    sync.Mutex
	err      error

	barrierMu     sync.Mutex
	closeBarriers map[uint64]*sessionCloseState

	versionMu         sync.RWMutex
	versionForSession func(uint64) uint16

	bandwidth    bandwidthEstimator
	idleRequests chan sessionIdleRequest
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
	runtime := &Runtime{
		conn:          conn,
		handler:       handler,
		profile:       profile,
		ctx:           ctx,
		cancel:        cancel,
		writer:        NewPriorityWriterWithWriteTimeout(conn, writeTimeout),
		metrics:       &runtimeMetrics{},
		done:          make(chan struct{}),
		closeBarriers: make(map[uint64]*sessionCloseState),
		idleRequests:  make(chan sessionIdleRequest),
	}
	// 只对 TCP 连接启动；非 TCP / 不支持的平台会在内部直接返回。
	runtime.startCapacitySampler(ctx, conn)
	return runtime
}

func (r *Runtime) Metrics() RuntimeMetricsSnapshot {
	return r.metrics.snapshot(r.writer.metricsSnapshot())
}

func (r *Runtime) Run() error {
	heartbeats := make(chan controlFrame, heartbeatLaneCapacity)
	lifecycle := make(chan controlFrame, lifecycleLaneCapacity)
	data := make(chan dataIngress, dataPipelineCapacity)
	dataSlots := make(chan struct{}, dataPipelineCapacity)
	dataCompletions := make(chan *dataTask, dataWorkerCapacity)
	dataWorkers := make([]chan *dataTask, dataWorkerCapacity)
	for index := range dataWorkers {
		dataWorkers[index] = make(chan *dataTask, 1)
		go r.runDataWorker(dataWorkers[index], dataCompletions)
	}

	go r.runLane(heartbeats)
	go r.runLifecycleLane(lifecycle)
	go r.runDataScheduler(data, dataSlots, dataCompletions, dataWorkers, r.idleRequests)

	buffer := make([]byte, frame.MaxPayloadSize)

	for {
		conn := r.currentConn()
		if conn == nil {
			return nil
		}
		payload, err := frame.ReadFrameInto(conn, buffer)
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
			select {
			case dataSlots <- struct{}{}:
			case <-r.done:
				return r.terminalError()
			}
			select {
			case data <- dataIngress{
				frame:               classified.Frame,
				admittedBeforeClose: !r.sessionCloseStarted(classified.Frame.Header.SessionID),
			}:
			case <-r.done:
				<-dataSlots
				return r.terminalError()
			}
			continue
		}

		r.metrics.observeControlRead()
		control := controlFrame{frame: classified.Frame, readAt: time.Now()}
		select {
		case target <- control:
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
	admittedBeforeClose bool
}

func (r *Runtime) Close() error {
	r.stop(nil)
	return nil
}

// SetVersionLookup lets the protocol layer report the compact version a
// session currently encodes with, so read responses can carry it in the queue.
func (r *Runtime) SetVersionLookup(lookup func(sessionID uint64) uint16) {
	r.versionMu.Lock()
	r.versionForSession = lookup
	r.versionMu.Unlock()
}

func (r *Runtime) currentVersion(sessionID uint64) uint16 {
	r.versionMu.RLock()
	lookup := r.versionForSession
	r.versionMu.RUnlock()
	if lookup == nil {
		return 0
	}
	return lookup(sessionID)
}

func (r *Runtime) SetSessionPaused(sessionID uint64, paused bool) {
	r.mu.RLock()
	writer := r.writer
	r.mu.RUnlock()
	if writer != nil {
		writer.SetSessionPaused(sessionID, paused)
	}
}

func (r *Runtime) RewriteSessionNormalFrames(sessionID uint64, rewrite func(payload []byte, rawLen uint32, version uint16) []byte) int {
	r.mu.RLock()
	writer := r.writer
	r.mu.RUnlock()
	if writer == nil {
		return 0
	}
	return writer.RewriteSessionNormalFrames(sessionID, rewrite)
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
			r.metrics.observeControlHandlerStart(frame.readAt, time.Now())
			response, err := r.handleFrame(frame.frame)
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
			r.metrics.observeControlHandlerStart(frame.readAt, time.Now())
			sessionID, isClose := frame.frame.Header.SessionID, frame.frame.Header.OpCode == proto.OpSessionCloseNotice && frame.frame.Header.Flags == proto.FlagNotice
			response, err := r.handleFrame(frame.frame)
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

type sessionIdleRequest struct {
	sessionID uint64
	done      chan struct{}
}

type dataTask struct {
	frame               Frame
	sessionID           uint64
	opCode              uint8
	workerID            uint8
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
	workers []chan *dataTask,
	idleRequests <-chan sessionIdleRequest,
) {
	queues := make(map[uint64]*dataSessionQueue)
	idleWaiters := make(map[uint64][]chan struct{})
	busy := make([]bool, len(workers))
	notifyIdle := func(sessionID uint64) {
		queue := queues[sessionID]
		if queue != nil && (len(queue.pending) > 0 || queue.activeReads > 0 || queue.activeWrite) {
			return
		}
		for _, done := range idleWaiters[sessionID] {
			close(done)
		}
		delete(idleWaiters, sessionID)
	}
	for {
		for r.dispatchDataTask(queues, workers, busy) {
		}

		select {
		case <-r.done:
			return
		case req := <-idleRequests:
			if queue := queues[req.sessionID]; queue == nil || (len(queue.pending) == 0 && queue.activeReads == 0 && !queue.activeWrite) {
				close(req.done)
			} else {
				idleWaiters[req.sessionID] = append(idleWaiters[req.sessionID], req.done)
			}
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
				admittedBeforeClose: ingress.admittedBeforeClose,
			})
		case task := <-completions:
			if task.workerID == 0 || int(task.workerID) > len(busy) || !busy[task.workerID-1] {
				r.stop(errors.New("data scheduler worker accounting mismatch"))
				return
			}
			busy[task.workerID-1] = false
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
			default:
				r.stop(errors.New("data scheduler slot accounting mismatch"))
				return
			}
			if len(queue.pending) == 0 && queue.activeReads == 0 && !queue.activeWrite {
				delete(queues, task.sessionID)
			}
			notifyIdle(task.sessionID)
		}
	}
}

// WaitSessionIdle waits until every admitted data task of the session has
// enqueued its response. Pausing uses it before acknowledging, so no frame
// encoded with the old version can appear after the renegotiation.
func (r *Runtime) WaitSessionIdle(sessionID uint64, timeout time.Duration) bool {
	done := make(chan struct{})
	select {
	case r.idleRequests <- sessionIdleRequest{sessionID: sessionID, done: done}:
	case <-r.done:
		return false
	}
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case <-done:
		return true
	case <-timer.C:
		return false
	case <-r.done:
		return false
	}
}

func (r *Runtime) dispatchDataTask(
	queues map[uint64]*dataSessionQueue,
	workers []chan *dataTask,
	busy []bool,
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

		dispatched := false
		for index := range workers {
			if busy[index] {
				continue
			}
			task.workerID = uint8(index + 1)
			workers[index] <- task
			busy[index] = true
			dispatched = true
			break
		}
		if !dispatched {
			continue
		}

		queue.pending = queue.pending[1:]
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
			task.frame.BandwidthGbps = r.bandwidth.gbps()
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
				rawLen := uint32(0)
				if task.frame.Header.OpCode == proto.OpReadAt && len(task.frame.Body) >= proto.ReadBodySize {
					rawLen = binary.BigEndian.Uint32(task.frame.Body[8:12])
				}
				if err := r.writer.WriteResponsePayloadWithMetaContext(
					context.Background(),
					response,
					rawLen,
					r.currentVersion(task.sessionID),
				); err != nil {
					r.stop(err)
					return
				}
			}
			select {
			case completions <- task:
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
