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

// deliveredEstimator 是发送端“已交付字节速率”的滑动窗口最大值。
// 采样器每 100 ms 喂一次；0 表示这一拍没有新增已确认字节。
//
// 用交付速率而不是 cwnd/RTT：cwnd 会被队列膨胀撑大，也会在 app-limited
// 时停在小值；交付速率是实际穿过了瓶颈的速率，对 bufferbloat 稳健。
// 窗口取 20 秒（200 个 100 ms 槽），让顺序阶段的速率能覆盖随后的随机阶段；
// 100 ms 的采样粒度能抓住 0.25 s 级的顺序读突发。
const deliveredWindowSlots = 200

type deliveredEstimator struct {
	slots   [deliveredWindowSlots]atomic.Uint64
	next    int
	maxBits atomic.Uint64
}

var wireDelivered deliveredEstimator

func (e *deliveredEstimator) observe(gbps float64) {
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

func (e *deliveredEstimator) estimate() float64 {
	return math.Float64frombits(e.maxBits.Load())
}

func (e *deliveredEstimator) reset() {
	for index := range e.slots {
		e.slots[index].Store(0)
	}
	e.next = 0
	e.maxBits.Store(0)
}

// ObserveDeliveredGbps 记录一次“已交付速率”采样（Gbps）；0 表示这一拍
// 没有新增字节，用来让窗口自然老化。
func ObserveDeliveredGbps(gbps float64) {
	wireDelivered.observe(gbps)
}

// DeliveredGbps 返回窗口内的已交付速率最大值；0 表示还没有样本。
func DeliveredGbps() float64 {
	return wireDelivered.estimate()
}

// SelectionGbps 是压缩选列用的唯一链路信号：窗口化已交付速率。
// 没有样本时返回 0，静态表走最小最大兜底列。
func SelectionGbps() float64 {
	return DeliveredGbps()
}
