package storage

import (
	"context"
	"sync"
)

// ioGate admits concurrent readers or one writer (including Close).
// Only contended acquisitions allocate a wakeup channel. A queued writer
// stops new readers so a steady read stream cannot indefinitely delay Close.
type ioGate struct {
	mu                      sync.Mutex
	readers, waitingWriters int
	writing                 bool
	changed                 chan struct{}
}

func (g *ioGate) acquire(ctx context.Context, write bool) error {
	g.mu.Lock()
	defer g.mu.Unlock()
	if write {
		g.waitingWriters++
	}
	for {
		if err := ctx.Err(); err != nil {
			if write {
				g.waitingWriters--
				if g.waitingWriters == 0 {
					g.wake()
				}
			}
			return err
		}
		if !g.writing {
			if write && g.readers == 0 {
				g.waitingWriters--
				g.writing = true
				return nil
			}
			if !write && g.waitingWriters == 0 {
				g.readers++
				return nil
			}
		}
		if g.changed == nil {
			g.changed = make(chan struct{})
		}
		ready := g.changed
		g.mu.Unlock()
		select {
		case <-ctx.Done():
		case <-ready:
		}
		g.mu.Lock()
	}
}

func (g *ioGate) release(write bool) {
	g.mu.Lock()
	defer g.mu.Unlock()
	if write {
		g.writing = false
	} else {
		g.readers--
	}
	if g.readers == 0 {
		g.wake()
	}
}

func (g *ioGate) wake() {
	if g.changed != nil {
		close(g.changed)
		g.changed = nil
	}
}
