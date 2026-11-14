package sessionio

import "testing"

func TestBandwidthEstimatorIsPerInstance(t *testing.T) {
	fast := &bandwidthEstimator{}
	slow := &bandwidthEstimator{}
	fast.observe(10)
	slow.observe(1)
	if got := fast.gbps(); got != 10 {
		t.Fatalf("fast gbps = %v", got)
	}
	if got := slow.gbps(); got != 1 {
		t.Fatalf("slow gbps = %v", got)
	}
}
