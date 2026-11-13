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

func TestDeliveredEstimatorKeepsWindowMax(t *testing.T) {
	var estimator deliveredEstimator
	if estimator.estimate() != 0 {
		t.Fatal("empty delivered estimator should report unknown")
	}
	estimator.observe(2.0)
	if got := estimator.estimate(); got != 2.0 {
		t.Fatalf("window max = %.4f, want 2", got)
	}
	for i := 0; i < deliveredWindowSlots-1; i++ {
		estimator.observe(0)
	}
	if got := estimator.estimate(); got != 2.0 {
		t.Fatalf("high sample should still be inside the window, got %.4f", got)
	}
	estimator.observe(0)
	if got := estimator.estimate(); got != 0 {
		t.Fatalf("high sample should have slid out, got %.4f", got)
	}
}

func TestSelectionGbpsUsesDeliveredRateOnly(t *testing.T) {
	wireDelivered.reset()
	defer wireDelivered.reset()
	// busy-time 有样本也不应参与选列。
	ObserveWriteBandwidth(16*1024, 131072*time.Nanosecond)
	if got := SelectionGbps(); got != 0 {
		t.Fatalf("SelectionGbps = %.4f, want 0 before any delivered sample", got)
	}
	ObserveDeliveredGbps(3.0)
	if got := SelectionGbps(); got != 3.0 {
		t.Fatalf("SelectionGbps = %.4f, want 3", got)
	}
}
