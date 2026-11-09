// 发送端在线策略：按桶学 saving_ratio 和 cpu_per_byte，用当前带宽估计选码。
//
// 它不分类、不编码、不读链路参数；调用方传入桶名、原始长度和编码结果。
// 桶名由调用方固定，数量不超过 adaptiveMaxBuckets，状态大小有界。
package compact

import "math"

const (
	adaptiveSavingRadius  = 0.25
	adaptiveCPURadius     = 0.5
	adaptiveMarginRatio   = 0.01
	adaptiveExploreEvery  = 256
	adaptiveDiscount      = 0.95
	adaptiveAlpha         = 0.05
	adaptiveDefaultGbps   = 0.1
	adaptiveMaxBuckets    = 256
	adaptiveBandwidthLag  = 0.1
	adaptiveBandwidthJump = 4.0
)

var adaptiveArms = [3]byte{CodecZstd1, CodecZstd3, CodecZstdHigh}

// BandwidthEstimator 从一次完整 frame 的写入耗时估计链路带宽。
// 只接受至少 8 KiB、至少 1 µs 的样本；首样本直接采用，之后按 10% 更新。
// 连续两帧出现 4 倍以上变化时直接跳到新样本，避免链路切换后 EWMA 拖尾。
type BandwidthEstimator struct {
	gbps    float64
	samples int
	large   int
}

func NewBandwidthEstimator() *BandwidthEstimator {
	return &BandwidthEstimator{}
}

func (e *BandwidthEstimator) Observe(bytes int, busyNS int64) {
	if bytes < 8*1024 || busyNS < 1_000 {
		return
	}
	sample := 8 * float64(bytes) / float64(busyNS)
	sample = math.Max(0.001, math.Min(100, sample))
	if e.samples == 0 {
		e.gbps = sample
		e.large = 0
	} else if sample > e.gbps*adaptiveBandwidthJump || sample*adaptiveBandwidthJump < e.gbps {
		e.large++
		if e.large >= 2 {
			e.gbps = sample
			e.large = 0
		}
	} else {
		e.large = 0
		e.gbps = (1-adaptiveBandwidthLag)*e.gbps + adaptiveBandwidthLag*sample
	}
	e.samples++
}

func (e *BandwidthEstimator) Gbps() float64 {
	if e.samples == 0 {
		return adaptiveDefaultGbps
	}
	return e.gbps
}

// AdaptivePolicy 按桶维护三个压缩码的 EWMA，并按带宽估计选码。
// 一个发送端持有一个，不跨盘复用；不做锁，调用方串行使用。
type AdaptivePolicy struct {
	buckets      map[string]*adaptiveBucket
	bandwidth    BandwidthEstimator
	calls        int
	explorations int
}

type adaptiveBucket struct {
	arms    [3]adaptiveArm
	current byte
}

type adaptiveArm struct {
	n      float64
	saving float64
	cpu    float64
}

func NewAdaptivePolicy() *AdaptivePolicy {
	return &AdaptivePolicy{buckets: map[string]*adaptiveBucket{}}
}

// ObserveWrite 让带宽估计吃一帧的实际字节数和写入耗时。
func (p *AdaptivePolicy) ObserveWrite(bytes int, busyNS int64) {
	p.bandwidth.Observe(bytes, busyNS)
}

func (p *AdaptivePolicy) BandwidthGbps() float64 {
	return p.bandwidth.Gbps()
}

func (p *AdaptivePolicy) Explorations() int {
	return p.explorations
}

// Seed 用离线表的均值和伪计数初始化一个桶，给冷启动用。
func (p *AdaptivePolicy) Seed(bucket string, code byte, saving, cpu, n float64) {
	if n <= 0 {
		return
	}
	b := p.bucket(bucket, true)
	if b == nil {
		return
	}
	index := adaptiveArmIndex(code)
	if index < 0 {
		return
	}
	arm := &b.arms[index]
	arm.n = n
	arm.saving = saving
	arm.cpu = cpu
}

// Choose 选择这次要尝试的压缩码。返回 raw 时调用方直接发原始字节。
func (p *AdaptivePolicy) Choose(bucket string, rawLen int) byte {
	if rawLen < 1024 {
		return CodecRaw
	}
	p.calls++
	b := p.bucket(bucket, true)
	if b == nil {
		return CodecRaw
	}
	bps := p.bandwidth.Gbps()
	var ucb, lcb [3]float64
	for index := range adaptiveArms {
		arm := &b.arms[index]
		radius := adaptiveSavingRadius / math.Sqrt(1+arm.n)
		cpuRadius := adaptiveCPURadius / math.Sqrt(1+arm.n)
		ucb[index] = 8*(arm.saving+radius)/bps - (arm.cpu - cpuRadius)
		lcb[index] = 8*(arm.saving-radius)/bps - (arm.cpu + cpuRadius)
	}
	if p.calls%adaptiveExploreEvery == 0 {
		p.explorations++
		return adaptiveArms[bestAdaptiveIndex(ucb[:])]
	}
	margin := adaptiveMarginRatio * 8 / bps
	current := adaptiveArmIndex(b.current)
	best := bestAdaptiveIndex(lcb[:])
	if current < 0 {
		if lcb[best] > margin {
			return adaptiveArms[best]
		}
		return CodecRaw
	}
	if lcb[best] > lcb[current]+margin && lcb[best] > margin {
		return adaptiveArms[best]
	}
	if lcb[current] < -margin {
		return CodecRaw
	}
	return adaptiveArms[current]
}

// Observe 记录一次已经完成的尝试。bodyLen 是收益线回退之后的实际 body。
func (p *AdaptivePolicy) Observe(bucket string, code byte, rawLen, bodyLen int, encodeNS int64) {
	if rawLen <= 0 {
		return
	}
	b := p.bucket(bucket, true)
	if b == nil {
		return
	}
	if code == CodecRaw {
		b.current = CodecRaw
		return
	}
	index := adaptiveArmIndex(code)
	if index < 0 {
		return
	}
	saving := float64(rawLen-bodyLen) / float64(rawLen)
	if saving < 0 {
		saving = 0
	}
	if saving > 1 {
		saving = 1
	}
	cpu := float64(encodeNS) / float64(rawLen)
	if cpu < 0 {
		cpu = 0
	}
	arm := &b.arms[index]
	if arm.n == 0 {
		arm.n = 1
		arm.saving = saving
		arm.cpu = cpu
	} else {
		arm.n = adaptiveDiscount*arm.n + 1
		arm.saving = (1-adaptiveAlpha)*arm.saving + adaptiveAlpha*saving
		arm.cpu = (1-adaptiveAlpha)*arm.cpu + adaptiveAlpha*cpu
	}
	b.current = code
}

func (p *AdaptivePolicy) bucket(name string, create bool) *adaptiveBucket {
	if p.buckets == nil {
		if !create {
			return nil
		}
		p.buckets = map[string]*adaptiveBucket{}
	}
	b := p.buckets[name]
	if b == nil && create {
		if len(p.buckets) >= adaptiveMaxBuckets {
			return nil
		}
		b = &adaptiveBucket{current: CodecRaw}
		p.buckets[name] = b
	}
	return b
}

func adaptiveArmIndex(code byte) int {
	switch code {
	case CodecZstd1:
		return 0
	case CodecZstd3:
		return 1
	case CodecZstdHigh:
		return 2
	}
	return -1
}

func bestAdaptiveIndex(values []float64) int {
	best := 0
	for index := 1; index < len(values); index++ {
		if values[index] > values[best] {
			best = index
		}
	}
	return best
}
