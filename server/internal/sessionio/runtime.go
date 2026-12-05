package sessionio

import (
	"context"
	"net"
	"sync"
	"time"

	"yumedisk/server/internal/sessionio/capacity"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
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

// FrameHandler consumes an already classified business frame. The transport
// runtime only accepts handlers that implement this interface.
type FrameHandler interface {
	HandleFrame(frame frameclass.Frame) ([]byte, error)
}

// ContextFrameHandler is optional. It lets a data handler observe connection
// shutdown without changing the synchronous control-handler contract.
type ContextFrameHandler interface {
	HandleFrameContext(ctx context.Context, frame frameclass.Frame) ([]byte, error)
}

type Runtime struct {
	conn    net.Conn
	handler FrameHandler
	profile frameclass.ConnectionProfile
	ctx     context.Context
	cancel  context.CancelFunc

	mu       sync.RWMutex
	writer   *writer.PriorityWriter
	metrics  *runtimeMetrics
	done     chan struct{}
	stopOnce sync.Once
	errMu    sync.Mutex
	err      error

	barrierMu       sync.Mutex
	closeBarriers   map[uint64]*sessionCloseState
	dataPending     map[uint64]int
	dataIdleWaiters map[uint64]chan struct{}
	pauseSeen       map[uint64]bool

	dataAdmissionObserver func(sessionID uint64, admittedBeforePause bool)

	versionMu         sync.RWMutex
	versionForSession func(uint64) uint16

	sessionOwnership func(uint64) bool

	bandwidth *capacity.Estimator
}

func NewRuntimeWithProfile(
	conn net.Conn,
	handler FrameHandler,
	profile frameclass.ConnectionProfile,
	writeTimeout time.Duration,
) *Runtime {
	ctx, cancel := context.WithCancel(context.Background())
	runtime := &Runtime{
		conn:            conn,
		handler:         handler,
		profile:         profile,
		ctx:             ctx,
		cancel:          cancel,
		writer:          writer.NewPriorityWriterWithWriteTimeout(conn, writeTimeout),
		metrics:         &runtimeMetrics{},
		bandwidth:       capacity.NewEstimator(),
		done:            make(chan struct{}),
		closeBarriers:   make(map[uint64]*sessionCloseState),
		dataPending:     make(map[uint64]int),
		dataIdleWaiters: make(map[uint64]chan struct{}),
		pauseSeen:       make(map[uint64]bool),
	}
	// 只对 TCP 连接启动；非 TCP / 不支持的平台会在内部直接返回。
	runtime.bandwidth.StartSampler(ctx, conn)
	return runtime
}

func (r *Runtime) Metrics() RuntimeMetricsSnapshot {
	return r.metrics.snapshot(r.writer.Snapshot())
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

// SetSessionOwnershipLookup lets the protocol layer report whether a session
// ID belongs to this connection. Close notices for IDs that fail the lookup
// are ignored before any per-session state is allocated. Without a lookup
// every ID is treated as owned, which preserves transport-only runtimes.
func (r *Runtime) SetSessionOwnershipLookup(lookup func(sessionID uint64) bool) {
	r.mu.Lock()
	r.sessionOwnership = lookup
	r.mu.Unlock()
}

func (r *Runtime) sessionOwnedByConnection(sessionID uint64) bool {
	r.mu.RLock()
	lookup := r.sessionOwnership
	r.mu.RUnlock()
	return lookup == nil || lookup(sessionID)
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
		return writer.ErrConnectionClosed
	}
	return r.writer.WritePayload(payload)
}

func (r *Runtime) TryWritePayload(payload []byte) error {
	if r.currentConn() == nil {
		return writer.ErrConnectionClosed
	}
	return r.writer.TryWritePayload(payload)
}

func (r *Runtime) DropQueuedNormalPayload(payload []byte) int {
	return r.writer.DropQueuedNormalPayload(payload)
}

func (r *Runtime) WriteUrgentControl(payload []byte) error {
	if r.currentConn() == nil {
		return writer.ErrConnectionClosed
	}
	return r.writer.WriteUrgentControl(payload)
}

func (r *Runtime) TryWriteUrgentControl(payload []byte) error {
	if r.currentConn() == nil {
		return writer.ErrConnectionClosed
	}
	return r.writer.TryWriteUrgentControl(payload)
}

func (r *Runtime) currentConn() net.Conn {
	r.mu.RLock()
	conn := r.conn
	r.mu.RUnlock()
	return conn
}
func (r *Runtime) handleFrame(frame frameclass.Frame) ([]byte, error) {
	return r.handler.HandleFrame(frame)
}

func (r *Runtime) handleDataPayload(frame frameclass.Frame) ([]byte, error) {
	if handler, ok := r.handler.(ContextFrameHandler); ok {
		return handler.HandleFrameContext(r.ctx, frame)
	}
	return r.handler.HandleFrame(frame)
}

// SetDataAdmissionObserver installs a callback invoked by the read loop for
// every admitted data frame, before the frame enters the scheduler. The
// admittedBeforePause flag is the read-loop ordering marker; the gateway uses
// it to count pre-pause requests that still have to reach its storer writer.
func (r *Runtime) SetDataAdmissionObserver(observer func(sessionID uint64, admittedBeforePause bool)) {
	r.mu.Lock()
	r.dataAdmissionObserver = observer
	r.mu.Unlock()
}

func (r *Runtime) notifyDataAdmitted(sessionID uint64, admittedBeforePause bool) {
	r.mu.RLock()
	observer := r.dataAdmissionObserver
	r.mu.RUnlock()
	if observer != nil {
		observer(sessionID, admittedBeforePause)
	}
}

// WaitSessionDataIdle blocks until the session has no admitted data tasks left
// (request read until response enqueued). It returns false when the runtime is
// stopped first, or when a session close has started: a renegotiation waiting
// on this call must not hold the lifecycle lane that the queued close notice
// needs, and not-yet-started data tasks cannot drain past an active close
// barrier. The runtime stop / close start is the escape hatch; there is no
// arbitrary timeout.
func (r *Runtime) WaitSessionDataIdle(sessionID uint64) bool {
	if sessionID == 0 {
		return true
	}
	select {
	case <-r.done:
		return false
	default:
	}
	r.barrierMu.Lock()
	if _, closing := r.closeBarriers[sessionID]; closing {
		r.barrierMu.Unlock()
		return false
	}
	if r.dataPending[sessionID] == 0 {
		r.barrierMu.Unlock()
		return true
	}
	idle := r.dataIdleWaiters[sessionID]
	if idle == nil {
		idle = make(chan struct{})
		r.dataIdleWaiters[sessionID] = idle
	}
	r.barrierMu.Unlock()

	select {
	case <-idle:
		// The waiter is released both when the data drains and when a close
		// starts. A close must win, even if the channel was already closed by
		// the last data completion, so the caller never installs a version
		// into a session that is going away.
		if r.sessionCloseStarted(sessionID) {
			return false
		}
		return true
	case <-r.done:
		return false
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
		r.cancel()
		r.barrierMu.Lock()
		clear(r.closeBarriers)
		clear(r.dataPending)
		clear(r.dataIdleWaiters)
		clear(r.pauseSeen)
		r.barrierMu.Unlock()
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
