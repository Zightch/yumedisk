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
	estimator.observe(1024, 10*time.Millisecond)
	if estimator.estimate() != 0 {
		t.Fatal("small frames should not be sampled")
	}
}
