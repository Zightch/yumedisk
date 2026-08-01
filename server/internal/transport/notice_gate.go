package transport

import "sync"

type NoticeKey struct {
	ConnectionID uint64
	SessionID    uint64
}

// NoticeGate serializes the decision to enqueue data-changed and close
// notices. The send callback must only perform non-blocking queue admission.
type NoticeGate struct {
	mu     sync.Mutex
	closed map[NoticeKey]struct{}
}

func NewNoticeGate() *NoticeGate {
	return &NoticeGate{closed: make(map[NoticeKey]struct{})}
}

func (g *NoticeGate) SendDataChanged(key NoticeKey, send func() error) error {
	g.mu.Lock()
	defer g.mu.Unlock()
	if _, ok := g.closed[key]; ok {
		return nil
	}
	return send()
}

func (g *NoticeGate) SendClosed(key NoticeKey, send func() error) error {
	g.mu.Lock()
	defer g.mu.Unlock()
	if _, ok := g.closed[key]; ok {
		return nil
	}
	g.closed[key] = struct{}{}
	return send()
}

func (g *NoticeGate) ResetConnection(connectionID uint64) {
	g.mu.Lock()
	defer g.mu.Unlock()
	for key := range g.closed {
		if key.ConnectionID == connectionID {
			delete(g.closed, key)
		}
	}
}

func (g *NoticeGate) Reset() {
	g.mu.Lock()
	g.closed = make(map[NoticeKey]struct{})
	g.mu.Unlock()
}
