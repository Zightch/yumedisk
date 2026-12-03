package capacity

import "testing"

func TestBandwidthEstimatorIsPerInstance(t *testing.T) {
	fast := NewEstimator()
	slow := NewEstimator()
	fast.Observe(10)
	slow.Observe(1)
	if got := fast.Gbps(); got != 10 {
		t.Fatalf("fast gbps = %v", got)
	}
	if got := slow.Gbps(); got != 1 {
		t.Fatalf("slow gbps = %v", got)
	}
}
