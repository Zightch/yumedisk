package transport

import (
	"sync"
	"testing"
)

func TestNoticeGateDropsDataChangedAfterCloseDecision(t *testing.T) {
	t.Parallel()

	gate := NewNoticeGate()
	key := NoticeKey{ConnectionID: 7, SessionID: 11}
	var mu sync.Mutex
	var sent []string
	send := func(name string) func() error {
		return func() error {
			mu.Lock()
			sent = append(sent, name)
			mu.Unlock()
			return nil
		}
	}

	if err := gate.SendDataChanged(key, send("data")); err != nil {
		t.Fatalf("send data notice: %v", err)
	}
	if err := gate.SendClosed(key, send("close")); err != nil {
		t.Fatalf("send close notice: %v", err)
	}
	if err := gate.SendDataChanged(key, send("stale-data")); err != nil {
		t.Fatalf("send stale data notice: %v", err)
	}
	if err := gate.SendClosed(key, send("duplicate-close")); err != nil {
		t.Fatalf("send duplicate close notice: %v", err)
	}

	mu.Lock()
	defer mu.Unlock()
	if len(sent) != 2 || sent[0] != "data" || sent[1] != "close" {
		t.Fatalf("unexpected notice sequence: %v", sent)
	}
}
