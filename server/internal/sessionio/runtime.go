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
	describeCapacity      = 16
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
	HandleFrame(ctx context.Context, frame frameclass.Frame) ([]byte, error)
}

type Runtime struct {
	conn    net.Conn
	handler FrameHandler
	profile frameclass.ConnectionProfile
	ctx     context.Context
	cancel  context.CancelFunc

	writer   *writer.PriorityWriter
	metrics  *runtimeMetrics
	stopOnce sync.Once
	errMu    sync.Mutex
	err      error

	sessionMu        sync.Mutex
	sessions         map[uint64]*transportSession
	sessionOwnership func(uint64) bool

	bandwidth *capacity.Estimator
	workerWG  sync.WaitGroup
}

func NewRuntimeWithProfile(
	conn net.Conn,
	handler FrameHandler,
	profile frameclass.ConnectionProfile,
	writeTimeout time.Duration,
) *Runtime {
	ctx, cancel := context.WithCancel(context.Background())
	runtime := &Runtime{
		conn:      conn,
		handler:   handler,
		profile:   profile,
		ctx:       ctx,
		cancel:    cancel,
		writer:    writer.NewPriorityWriterWithWriteTimeout(conn, writeTimeout),
		metrics:   &runtimeMetrics{},
		bandwidth: capacity.NewEstimator(),
		sessions:  make(map[uint64]*transportSession),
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

// SetSessionOwnershipLookup installs the last ownership check before Open
// publication. Subsequent frames always require a published session.
func (r *Runtime) SetSessionOwnershipLookup(lookup func(sessionID uint64) bool) {
	r.sessionMu.Lock()
	r.sessionOwnership = lookup
	r.sessionMu.Unlock()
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
		r.cancel()
		r.sessionMu.Lock()
		clear(r.sessions)
		r.sessionMu.Unlock()
		r.writer.Close()
	})
}

func (r *Runtime) terminalError() error {
	r.errMu.Lock()
	err := r.err
	r.errMu.Unlock()
	return err
}
