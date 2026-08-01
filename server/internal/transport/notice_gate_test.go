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

func TestNoticeGateConcurrentCloseMakesDataChangedStale(t *testing.T) {
	t.Parallel()

	gate := NewNoticeGate()
	key := NoticeKey{ConnectionID: 9, SessionID: 17}
	var mu sync.Mutex
	var sent []string
	var wg sync.WaitGroup

	record := func(name string) func() error {
		return func() error {
			mu.Lock()
			sent = append(sent, name)
			mu.Unlock()
			return nil
		}
	}

	for index := 0; index < 32; index++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			_ = gate.SendDataChanged(key, record("data"))
		}()
	}
	wg.Add(1)
	go func() {
		defer wg.Done()
		_ = gate.SendClosed(key, record("close"))
	}()
	wg.Wait()

	mu.Lock()
	defer mu.Unlock()
	closeIndex := -1
	for index, name := range sent {
		if name == "close" {
			if closeIndex != -1 {
				t.Fatal("notice gate emitted close more than once")
			}
			closeIndex = index
		}
		if closeIndex != -1 && name == "data" {
			t.Fatalf("stale data notice emitted after close: %v", sent)
		}
	}
	if closeIndex == -1 {
		t.Fatalf("notice gate did not emit close: %v", sent)
	}
}
