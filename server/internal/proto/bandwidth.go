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

// EstimatedGbps 返回当前 busy-time 估计；0 表示还没有有效样本。
func EstimatedGbps() float64 {
	return wireBandwidth.estimate()
}

// capacityEstimator 是发送端的路径容量估计：由 transport 定期读 TCP 的
// cwnd/RTT，按 8·cwnd/RTT 折算成 Gbps。它不依赖当前队列深度，适合判断
// “链路本身有多快”；busy-time 则会被排队/背压拖低。
type capacityEstimator struct {
	gbpsBits atomic.Uint64
	samples  atomic.Uint32
}

var wireCapacity capacityEstimator

func (e *capacityEstimator) observe(gbps float64) {
	if gbps <= 0 || math.IsNaN(gbps) || math.IsInf(gbps, 0) {
		return
	}
	gbps = math.Max(0.001, math.Min(100, gbps))
	if e.samples.Load() == 0 {
		e.gbpsBits.Store(math.Float64bits(gbps))
	} else {
		for {
			old := e.gbpsBits.Load()
			next := 0.8*math.Float64frombits(old) + 0.2*gbps
			if e.gbpsBits.CompareAndSwap(old, math.Float64bits(next)) {
				break
			}
		}
	}
	e.samples.Add(1)
}

func (e *capacityEstimator) estimate() float64 {
	if e.samples.Load() == 0 {
		return 0
	}
	return math.Float64frombits(e.gbpsBits.Load())
}

func (e *capacityEstimator) reset() {
	e.gbpsBits.Store(0)
	e.samples.Store(0)
}

// ObserveCapacityGbps 记录一次 cwnd/RTT 容量采样（Gbps）。
func ObserveCapacityGbps(gbps float64) {
	wireCapacity.observe(gbps)
}

// CapacityGbps 返回当前容量估计；0 表示还没有有效样本。
func CapacityGbps() float64 {
	return wireCapacity.estimate()
}

// SelectionGbps 是压缩选列用的带宽：优先容量估计，没有容量样本时退回
// busy-time 估计；两者都没有时返回 0，静态表走最小最大兜底列。
func SelectionGbps() float64 {
	if capacity := CapacityGbps(); capacity > 0 {
		return capacity
	}
	return EstimatedGbps()
}
