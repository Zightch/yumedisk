package proto

import (
	"math"
	"sync/atomic"
	"time"
)

// 服务端数据面带宽估计：transport 写完一帧后喂入 socket busy 时间。
// 只用于版本 2 的静态表选列；没有样本时 EstimatedGbps 返回 0，表示未知。
type bandwidthEstimator struct {
	gbpsBits atomic.Uint64
	samples  atomic.Uint32
}

var wireBandwidth bandwidthEstimator

// 至少 8 KiB、至少 1 µs 的写批次才计入，与客户端的估计器门槛一致。
const (
	bandwidthSampleFloorBytes = 4 * 1024
	bandwidthSampleFloorNanos = 1_000
)

func (e *bandwidthEstimator) observe(bytes int, busy time.Duration) {
	if bytes < bandwidthSampleFloorBytes || busy.Nanoseconds() < bandwidthSampleFloorNanos {
		return
	}
	sample := 8 * float64(bytes) / float64(busy.Nanoseconds())
	if sample <= 0 || math.IsNaN(sample) || math.IsInf(sample, 0) {
		return
	}
	sample = math.Max(0.001, math.Min(100, sample))
	if e.samples.Load() == 0 {
		e.gbpsBits.Store(math.Float64bits(sample))
	} else {
		for {
			old := e.gbpsBits.Load()
			next := 0.9*math.Float64frombits(old) + 0.1*sample
			if e.gbpsBits.CompareAndSwap(old, math.Float64bits(next)) {
				break
			}
		}
	}
	e.samples.Add(1)
}

func (e *bandwidthEstimator) estimate() float64 {
	if e.samples.Load() == 0 {
		return 0
	}
	return math.Float64frombits(e.gbpsBits.Load())
}

// ObserveWriteBandwidth 记录一次完整帧的写入字节数和耗时。
func ObserveWriteBandwidth(bytes int, busy time.Duration) {
	wireBandwidth.observe(bytes, busy)
}

// EstimatedGbps 返回当前估计；0 表示还没有有效样本。
func EstimatedGbps() float64 {
	return wireBandwidth.estimate()
}
