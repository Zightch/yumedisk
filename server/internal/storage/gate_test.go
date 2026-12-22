package storage

import (
	"context"
	"testing"
	"time"
)

func TestCancelledWriterReopensReaderAdmission(t *testing.T) {
	var g ioGate
	if err := g.acquire(t.Context(), false); err != nil {
		t.Fatal(err)
	}
	defer g.release(false)
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- g.acquire(ctx, true) }()
	deadline := time.Now().Add(time.Second)
	for {
		g.mu.Lock()
		waiting := g.waitingWriters == 1
		g.mu.Unlock()
		if waiting {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("writer did not wait")
		}
	}
	next, stop := context.WithTimeout(t.Context(), time.Second)
	defer stop()
	cancel()
	if err := <-done; err != context.Canceled {
		t.Fatalf("writer: %v", err)
	}
	if err := g.acquire(next, false); err != nil {
		t.Fatalf("cancelled writer held reader: %v", err)
	}
	g.release(false)
}
