package transport

import (
	"sync/atomic"
	"time"
)

// RuntimeMetricsSnapshot contains counters and worst observed stage delays for
// control frames on one Runtime. The snapshot is safe to read while the
// connection is running.
type RuntimeMetricsSnapshot struct {
	ControlFramesRead        uint64
	ControlHandlersStarted   uint64
	ControlResponsesEnqueued uint64
	ControlReadToHandlerMax  time.Duration
	ControlReadToEnqueueMax  time.Duration
	UrgentWritesStarted      uint64
	UrgentWritesCompleted    uint64
	UrgentQueueWaitMax       time.Duration
	UrgentWriteDurationMax   time.Duration
}

type runtimeMetrics struct {
	controlFramesRead        atomic.Uint64
	controlHandlersStarted   atomic.Uint64
	controlResponsesEnqueued atomic.Uint64
	readToHandlerMax         atomic.Int64
	readToEnqueueMax         atomic.Int64
}

type writerMetrics struct {
	urgentWritesStarted    atomic.Uint64
	urgentWritesCompleted  atomic.Uint64
	urgentQueueWaitMax     atomic.Int64
	urgentWriteDurationMax atomic.Int64
}

type priorityWriterMetricsSnapshot struct {
	UrgentWritesStarted    uint64
	UrgentWritesCompleted  uint64
	UrgentQueueWaitMax     time.Duration
	UrgentWriteDurationMax time.Duration
}

func (m *runtimeMetrics) snapshot(writer priorityWriterMetricsSnapshot) RuntimeMetricsSnapshot {
	return RuntimeMetricsSnapshot{
		ControlFramesRead:        m.controlFramesRead.Load(),
		ControlHandlersStarted:   m.controlHandlersStarted.Load(),
		ControlResponsesEnqueued: m.controlResponsesEnqueued.Load(),
		ControlReadToHandlerMax:  time.Duration(m.readToHandlerMax.Load()),
		ControlReadToEnqueueMax:  time.Duration(m.readToEnqueueMax.Load()),
		UrgentWritesStarted:      writer.UrgentWritesStarted,
		UrgentWritesCompleted:    writer.UrgentWritesCompleted,
		UrgentQueueWaitMax:       writer.UrgentQueueWaitMax,
		UrgentWriteDurationMax:   writer.UrgentWriteDurationMax,
	}
}

func (m *runtimeMetrics) observeControlRead() {
	m.controlFramesRead.Add(1)
}

func (m *runtimeMetrics) observeControlHandlerStart(readAt, startedAt time.Time) {
	m.controlHandlersStarted.Add(1)
	atomicMaxDuration(&m.readToHandlerMax, startedAt.Sub(readAt))
}

func (m *runtimeMetrics) observeControlResponseEnqueued(readAt, enqueuedAt time.Time) {
	m.controlResponsesEnqueued.Add(1)
	atomicMaxDuration(&m.readToEnqueueMax, enqueuedAt.Sub(readAt))
}

func (m *writerMetrics) snapshot() priorityWriterMetricsSnapshot {
	return priorityWriterMetricsSnapshot{
		UrgentWritesStarted:    m.urgentWritesStarted.Load(),
		UrgentWritesCompleted:  m.urgentWritesCompleted.Load(),
		UrgentQueueWaitMax:     time.Duration(m.urgentQueueWaitMax.Load()),
		UrgentWriteDurationMax: time.Duration(m.urgentWriteDurationMax.Load()),
	}
}

func atomicMaxDuration(target *atomic.Int64, value time.Duration) {
	valueNanos := value.Nanoseconds()
	for {
		current := target.Load()
		if valueNanos <= current || target.CompareAndSwap(current, valueNanos) {
			return
		}
	}
}
