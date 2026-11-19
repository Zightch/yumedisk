package writer

import (
	"sync/atomic"
	"time"
)

// MetricsSnapshot contains the physical-writer counters observed for one
// connection. Values are safe to read while the writer is running.
type MetricsSnapshot struct {
	UrgentWritesStarted    uint64
	UrgentWritesCompleted  uint64
	UrgentQueueWaitMax     time.Duration
	UrgentWriteDurationMax time.Duration
}

type writerMetrics struct {
	urgentWritesStarted    atomic.Uint64
	urgentWritesCompleted  atomic.Uint64
	urgentQueueWaitMax     atomic.Int64
	urgentWriteDurationMax atomic.Int64
}

func (m *writerMetrics) snapshot() MetricsSnapshot {
	return MetricsSnapshot{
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
