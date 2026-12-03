package capacity

import (
	"math"
	"sync/atomic"
)

// deliveredWindowSlots is the sliding window length: 200 samples at 100 ms.
const deliveredWindowSlots = 200

// Estimator keeps the delivered-rate window for one connection.
type Estimator struct {
	slots   [deliveredWindowSlots]atomic.Uint64
	next    int
	maxBits atomic.Uint64
}

// NewEstimator returns an empty delivered-rate window.
func NewEstimator() *Estimator {
	return &Estimator{}
}

// Observe records one delivered-rate sample in Gbps. A zero sample lets the
// window age without adding a measurement.
func (e *Estimator) Observe(gbps float64) {
	if gbps < 0 || math.IsNaN(gbps) || math.IsInf(gbps, 0) {
		gbps = 0
	}
	gbps = math.Min(gbps, 100)
	e.slots[e.next].Store(math.Float64bits(gbps))
	e.next = (e.next + 1) % deliveredWindowSlots
	best := 0.0
	for index := range e.slots {
		value := math.Float64frombits(e.slots[index].Load())
		if value > best {
			best = value
		}
	}
	e.maxBits.Store(math.Float64bits(best))
}

// Gbps returns the maximum delivered rate in the current window.
func (e *Estimator) Gbps() float64 {
	return math.Float64frombits(e.maxBits.Load())
}
