package client

import (
	"context"
	"sync"
)

// enqueueBarrier tracks, per session, how many data requests were admitted
// before SessionPause at the client-facing read loop but have not yet been
// handed to the gateway->storer writer. SessionPause waits for this count to
// reach zero before forwarding the pause upstream, so the (FIFO) normal lane
// on the storer hop writes it after every earlier data frame.
type enqueueBarrier struct {
	mu       sync.Mutex
	sessions map[uint64]*enqueueSession
}

type enqueueSession struct {
	pending int
	idle    chan struct{} // open while pending > 0, closed when it reaches 0
}

func newEnqueueBarrier() *enqueueBarrier {
	return &enqueueBarrier{sessions: make(map[uint64]*enqueueSession)}
}

// Admit records one pre-pause data request entering the gateway data path.
func (b *enqueueBarrier) Admit(sessionID uint64) {
	if b == nil || sessionID == 0 {
		return
	}
	b.mu.Lock()
	session := b.sessions[sessionID]
	if session == nil {
		session = &enqueueSession{}
		b.sessions[sessionID] = session
	}
	if session.pending == 0 {
		session.idle = make(chan struct{})
	}
	session.pending++
	b.mu.Unlock()
}

func (b *enqueueBarrier) complete(sessionID uint64) {
	if b == nil || sessionID == 0 {
		return
	}
	b.mu.Lock()
	session := b.sessions[sessionID]
	if session == nil || session.pending == 0 {
		b.mu.Unlock()
		return
	}
	session.pending--
	if session.pending == 0 {
		close(session.idle)
		delete(b.sessions, sessionID)
	}
	b.mu.Unlock()
}

// Wait blocks until the session has no admitted-but-not-enqueued requests. It
// reports false when ctx is done first.
func (b *enqueueBarrier) Wait(ctx context.Context, sessionID uint64) bool {
	if b == nil || sessionID == 0 {
		return true
	}
	b.mu.Lock()
	session := b.sessions[sessionID]
	if session == nil || session.pending == 0 {
		b.mu.Unlock()
		return true
	}
	idle := session.idle
	b.mu.Unlock()

	select {
	case <-idle:
		return true
	case <-ctx.Done():
		return false
	}
}

// enqueueTicket is the per-request observer. It completes at most once: either
// when the storer data plane reports the request enqueued, or (as a safety net)
// when the gateway handler returns without reaching the writer.
type enqueueTicket struct {
	barrier   *enqueueBarrier
	sessionID uint64
	once      sync.Once
}

func (t *enqueueTicket) RequestEnqueued() {
	if t == nil {
		return
	}
	t.once.Do(func() { t.barrier.complete(t.sessionID) })
}
