// 发送端在线策略：按桶学 saving_ratio 和 cpu_per_byte，用当前带宽估计选码。
//
// 它不分类、不编码、不读链路参数；调用方传入桶名、原始长度和编码结果。
// 桶名由调用方固定，数量不超过 adaptiveMaxBuckets，状态大小有界。
package experiment

import "yumedisk/compact"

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
	adaptiveStaleFrames   = 4
	// 4 KiB 块在 1 Gbps 上约 32 µs，足够测量；只过滤更小的控制帧。
	bandwidthSampleFloorBytes = 4 * 1024
)

var adaptiveArms = [3]byte{compact.CodecZstd1, compact.CodecZstd3, compact.CodecZstdHigh}

// BandwidthEstimator 从一次完整 frame 的写入耗时估计链路带宽。
// 只接受至少 4 KiB、至少 1 µs 的样本；首样本直接采用，之后按 10% 更新。
// 连续两帧出现 4 倍以上变化时直接跳到新样本，避免链路切换后 EWMA 拖尾。
type BandwidthEstimator struct {
	gbps       float64
	samples    int
	large      int
	frames     int
	lastSample int
}

func NewBandwidthEstimator() *BandwidthEstimator {
	return &BandwidthEstimator{}
}

func (e *BandwidthEstimator) Observe(bytes int, busyNS int64) {
	e.frames++
	if bytes < bandwidthSampleFloorBytes || busyNS < 1_000 {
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
	e.lastSample = e.frames
}

// Stale 表示最近 threshold 帧都没有采到有效带宽样本。小帧（压缩后的元数据、
// solid-byte）长期更新不了估计时，调用方应该退回最小最大后悔兜底。
func (e *BandwidthEstimator) Stale(threshold int) bool {
	return e.samples == 0 || e.frames-e.lastSample > threshold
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
		return compact.CodecRaw
	}
	p.calls++
	b := p.bucket(bucket, true)
	if b == nil {
		return compact.CodecRaw
	}
	if p.bandwidth.Stale(adaptiveStaleFrames) {
		if code, ok := p.minimaxCode(b); ok {
			return code
		}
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
		return compact.CodecRaw
	}
	if lcb[best] > lcb[current]+margin && lcb[best] > margin {
		return adaptiveArms[best]
	}
	if lcb[current] < -margin {
		return compact.CodecRaw
	}
	return adaptiveArms[current]
}

// minimaxCode 在带宽未知时按三条带宽列的最小最大后悔值兜底。
func (p *AdaptivePolicy) minimaxCode(b *adaptiveBucket) (byte, bool) {
	bands := [3]float64{1, 0.1, 0.02}
	type arm struct {
		code   byte
		saving float64
		cpu    float64
		ok     bool
	}
	arms := [4]arm{
		{code: compact.CodecRaw, ok: true},
		{code: compact.CodecZstd1, saving: b.arms[0].saving, cpu: b.arms[0].cpu, ok: b.arms[0].n > 0},
		{code: compact.CodecZstd3, saving: b.arms[1].saving, cpu: b.arms[1].cpu, ok: b.arms[1].n > 0},
		{code: compact.CodecZstdHigh, saving: b.arms[2].saving, cpu: b.arms[2].cpu, ok: b.arms[2].n > 0},
	}
	best := byte(compact.CodecRaw)
	bestRegret := math.Inf(1)
	found := false
	for _, candidate := range arms {
		if !candidate.ok {
			continue
		}
		if candidate.code != compact.CodecRaw {
			found = true
		}
		worst := 0.0
		for _, band := range bands {
			cost := 8*(1-candidate.saving)/band + candidate.cpu
			lowest := 8 / band
			for _, other := range arms {
				if !other.ok {
					continue
				}
				value := 8*(1-other.saving)/band + other.cpu
				if value < lowest {
					lowest = value
				}
			}
			if lowest > 0 {
				if regret := cost/lowest - 1; regret > worst {
					worst = regret
				}
			}
		}
		if worst < bestRegret {
			bestRegret = worst
			best = candidate.code
		}
	}
	if !found {
		return 0, false
	}
	return best, true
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
	if code == compact.CodecRaw {
		b.current = compact.CodecRaw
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
		b = &adaptiveBucket{current: compact.CodecRaw}
		p.buckets[name] = b
	}
	return b
}

func adaptiveArmIndex(code byte) int {
	switch code {
	case compact.CodecZstd1:
		return 0
	case compact.CodecZstd3:
		return 1
	case compact.CodecZstdHigh:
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
