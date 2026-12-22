package experiment

import "yumedisk/compact"

import (
	"math"
	"testing"
)

func newTestPolicy(gbps float64) *AdaptivePolicy {
	p := NewAdaptivePolicy()
	bytes := 32768
	p.ObserveWrite(bytes, int64(8*float64(bytes)/gbps))
	return p
}

func TestBandwidthEstimatorConverges(t *testing.T) {
	e := NewBandwidthEstimator()
	if got := e.Gbps(); math.Abs(got-0.1) > 1e-9 {
		t.Fatalf("initial Gbps = %v, want 0.1", got)
	}
	e.Observe(10000, 80000)
	if got := e.Gbps(); math.Abs(got-1) > 1e-9 {
		t.Fatalf("first sample Gbps = %v, want 1", got)
	}
	for i := 0; i < 100; i++ {
		e.Observe(10000, 80000)
	}
	if got := e.Gbps(); math.Abs(got-1) > 1e-6 {
		t.Fatalf("steady Gbps = %v, want 1", got)
	}
	e.Observe(10000, 8000000)
	if got := e.Gbps(); got < 0.9 {
		t.Fatalf("outlier dropped Gbps to %v, want above 0.9", got)
	}
}

func TestBandwidthEstimatorTracksStep(t *testing.T) {
	e := NewBandwidthEstimator()
	for i := 0; i < 20; i++ {
		e.Observe(10000, 80000)
	}
	for i := 0; i < 40; i++ {
		e.Observe(10000, 4000000)
	}
	if got := e.Gbps(); got > 0.05 {
		t.Fatalf("step response Gbps = %v, want below 0.05", got)
	}
}

func TestBandwidthEstimatorJumpsOnTwoLargeSamples(t *testing.T) {
	e := NewBandwidthEstimator()
	for i := 0; i < 20; i++ {
		e.Observe(10000, 80000)
	}
	e.Observe(10000, 4000000)
	e.Observe(10000, 4000000)
	if got := e.Gbps(); got > 0.03 {
		t.Fatalf("jump Gbps = %v, want below 0.03", got)
	}
}

func TestBandwidthEstimatorIgnoresOneOutlier(t *testing.T) {
	e := NewBandwidthEstimator()
	for i := 0; i < 20; i++ {
		e.Observe(10000, 80000)
	}
	e.Observe(10000, 8000000)
	if got := e.Gbps(); got < 0.9 {
		t.Fatalf("one outlier dropped Gbps to %v, want above 0.9", got)
	}
}

func TestBandwidthEstimatorSmoothsSmallChanges(t *testing.T) {
	e := NewBandwidthEstimator()
	for i := 0; i < 20; i++ {
		e.Observe(10000, 80000)
	}
	e.Observe(10000, 160000)
	if got := e.Gbps(); got < 0.9 {
		t.Fatalf("small change Gbps = %v, want above 0.9", got)
	}
}

func TestBandwidthEstimatorIgnoresSmallSamples(t *testing.T) {
	e := NewBandwidthEstimator()
	e.Observe(4*1024-1, 1000)
	e.Observe(4*1024, 999)
	if got := e.Gbps(); math.Abs(got-0.1) > 1e-9 {
		t.Fatalf("small samples changed Gbps to %v", got)
	}
	e.Observe(4*1024, 1000)
	if got := e.Gbps(); got <= 1 {
		t.Fatalf("large sample Gbps = %v, want above 1", got)
	}
}

func TestAdaptivePolicyPicksZstd1WhenItPays(t *testing.T) {
	p := newTestPolicy(1)
	for i := 0; i < 10; i++ {
		p.Observe("b", compact.CodecZstd1, 32768, 2048, 32768)
	}
	if got := p.Choose("b", 32768); got != compact.CodecZstd1 {
		t.Fatalf("Choose = %d, want zstd-1", got)
	}
}

func TestAdaptivePolicyReturnsRawWhenCompressionIsSlow(t *testing.T) {
	p := newTestPolicy(1)
	for i := 0; i < 10; i++ {
		p.Observe("b", compact.CodecZstd1, 32768, 32500, 32768*5)
	}
	if got := p.Choose("b", 32768); got != compact.CodecRaw {
		t.Fatalf("Choose = %d, want raw", got)
	}
}

func TestAdaptivePolicyUsesBandwidth(t *testing.T) {
	low := newTestPolicy(0.02)
	high := newTestPolicy(1)
	for i := 0; i < 10; i++ {
		low.Observe("b", compact.CodecZstd1, 32768, 22937, 32768*3)
		high.Observe("b", compact.CodecZstd1, 32768, 22937, 32768*3)
	}
	if got := low.Choose("b", 32768); got != compact.CodecZstd1 {
		t.Fatalf("20 Mbps Choose = %d, want zstd-1", got)
	}
	if got := high.Choose("b", 32768); got != compact.CodecRaw {
		t.Fatalf("1 Gbps Choose = %d, want raw", got)
	}
}

func TestAdaptivePolicyExploresOnAToken(t *testing.T) {
	p := NewAdaptivePolicy()
	for i := 0; i < 255; i++ {
		if got := p.Choose("b", 32768); got != compact.CodecRaw {
			t.Fatalf("call %d = %d, want raw", i, got)
		}
	}
	if got := p.Choose("b", 32768); got != compact.CodecZstd1 {
		t.Fatalf("explore call = %d, want zstd-1", got)
	}
	if got := p.Choose("b", 32768); got != compact.CodecRaw {
		t.Fatalf("after explore = %d, want raw", got)
	}
	if got := p.Explorations(); got != 1 {
		t.Fatalf("explorations = %d, want 1", got)
	}
}

func TestAdaptivePolicyAdaptsToContentShift(t *testing.T) {
	p := newTestPolicy(1)
	for i := 0; i < 20; i++ {
		p.Observe("b", compact.CodecZstd1, 32768, 3277, 32768)
	}
	if got := p.Choose("b", 32768); got != compact.CodecZstd1 {
		t.Fatalf("before shift Choose = %d, want zstd-1", got)
	}
	for i := 0; i < 100; i++ {
		p.Observe("b", compact.CodecZstd1, 32768, 32768, 32768*5)
	}
	if got := p.Choose("b", 32768); got != compact.CodecRaw {
		t.Fatalf("after shift Choose = %d, want raw", got)
	}
}

func TestAdaptivePolicySeedsAndKeepsBucketsSeparate(t *testing.T) {
	p := newTestPolicy(1)
	p.Seed("a", compact.CodecZstd1, 0.9, 1, 8)
	p.Seed("b", compact.CodecZstd1, 0, 10, 8)
	if got := p.Choose("a", 32768); got != compact.CodecZstd1 {
		t.Fatalf("bucket a Choose = %d, want zstd-1", got)
	}
	if got := p.Choose("b", 32768); got != compact.CodecRaw {
		t.Fatalf("bucket b Choose = %d, want raw", got)
	}
}

func TestAdaptivePolicySwitchesToBetterArm(t *testing.T) {
	p := newTestPolicy(1)
	p.Observe("b", compact.CodecZstd1, 32768, 30000, 32768*3)
	p.Seed("b", compact.CodecZstd3, 0.9, 1, 8)
	if got := p.Choose("b", 32768); got != compact.CodecZstd3 {
		t.Fatalf("Choose = %d, want zstd-3", got)
	}
}

func TestAdaptivePolicyKeepsShortPayloadsRaw(t *testing.T) {
	p := NewAdaptivePolicy()
	if got := p.Choose("b", 512); got != compact.CodecRaw {
		t.Fatalf("short payload Choose = %d, want raw", got)
	}
}

func TestBandwidthEstimatorStale(t *testing.T) {
	estimator := NewBandwidthEstimator()
	if !estimator.Stale(4) {
		t.Fatal("new estimator should be stale")
	}
	estimator.Observe(16384, 131072) // 1 Gbps
	if estimator.Stale(4) {
		t.Fatal("accepted sample should clear staleness")
	}
	for i := 0; i < 4; i++ {
		estimator.Observe(64, 1000) // rejected: below 4 KiB
	}
	if estimator.Stale(4) {
		t.Fatal("four rejected frames should not exceed the threshold")
	}
	estimator.Observe(64, 1000)
	if !estimator.Stale(4) {
		t.Fatal("fifth rejected frame should be stale")
	}
}

func TestAdaptivePolicyMinimaxWhenStale(t *testing.T) {
	policy := NewAdaptivePolicy()
	policy.Seed("b", compact.CodecZstd1, 0.4, 1.0, 8)
	policy.Seed("b", compact.CodecZstd3, 0.45, 6.0, 8)
	if got := policy.Choose("b", 32768); got != compact.CodecZstd1 {
		t.Fatalf("stale minimax = %d, want zstd-1", got)
	}
}
