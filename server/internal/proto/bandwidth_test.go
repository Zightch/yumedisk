package proto

import (
	"math"
	"testing"
	"time"
)

func TestBandwidthEstimatorConverges(t *testing.T) {
	var estimator bandwidthEstimator
	if estimator.estimate() != 0 {
		t.Fatal("empty estimator should report unknown")
	}
	// 16 KiB in 131072 ns = 1 Gbps.
	for i := 0; i < 40; i++ {
		estimator.observe(16*1024, 131072*time.Nanosecond)
	}
	if got := estimator.estimate(); math.Abs(got-1) > 0.02 {
		t.Fatalf("estimate = %.4f, want ~1", got)
	}
	// 16 KiB in 6.5536 ms = 20 Mbps.
	for i := 0; i < 80; i++ {
		estimator.observe(16*1024, 6_553_600*time.Nanosecond)
	}
	if got := estimator.estimate(); math.Abs(got-0.02) > 0.002 {
		t.Fatalf("estimate = %.4f, want ~0.02", got)
	}
}

func TestBandwidthEstimatorIgnoresSmallFrames(t *testing.T) {
	var estimator bandwidthEstimator
	estimator.observe(2048, 10*time.Millisecond)
	if estimator.estimate() != 0 {
		t.Fatal("small frames should not be sampled")
	}
}

func TestCapacityEstimatorConverges(t *testing.T) {
	var estimator capacityEstimator
	if estimator.estimate() != 0 {
		t.Fatal("empty capacity estimator should report unknown")
	}
	for i := 0; i < 40; i++ {
		estimator.observe(2.0)
	}
	if got := estimator.estimate(); math.Abs(got-2.0) > 0.02 {
		t.Fatalf("capacity estimate = %.4f, want ~2", got)
	}
	for i := 0; i < 60; i++ {
		estimator.observe(0.2)
	}
	if got := estimator.estimate(); math.Abs(got-0.2) > 0.05 {
		t.Fatalf("capacity estimate = %.4f, want ~0.2", got)
	}
}

func TestSelectionGbpsPrefersCapacity(t *testing.T) {
	wireCapacity.reset()
	defer wireCapacity.reset()
	ObserveCapacityGbps(5.0)
	if got := SelectionGbps(); math.Abs(got-5.0) > 0.001 {
		t.Fatalf("SelectionGbps = %.4f, want 5", got)
	}
	wireCapacity.reset()
	// 没有容量样本时退回 busy-time；这里只验证不返回容量值。
	if got := SelectionGbps(); got == 5.0 {
		t.Fatalf("SelectionGbps should not keep the stale capacity value")
	}
}
