package client

import (
	"log"
	"sync"

	"yumedisk/server/internal/sessionio"
)

// NoticeRuntime owns the connection index
// used by the session close and data-changed notices.
type NoticeRuntime struct {
	logPrefix string

	mu       sync.RWMutex
	runtimes map[uint64]*sessionio.Runtime
}

func (n *NoticeRuntime) prefix() string { return n.logPrefix }

func NewNoticeRuntime(logPrefix string) *NoticeRuntime {
	return &NoticeRuntime{
		logPrefix: logPrefix,
		runtimes:  make(map[uint64]*sessionio.Runtime),
	}
}

func (n *NoticeRuntime) BindRuntime(connectionID uint64, runtime *sessionio.Runtime) {
	if runtime == nil {
		return
	}
	n.mu.Lock()
	n.runtimes[connectionID] = runtime
	n.mu.Unlock()
}

func (n *NoticeRuntime) UnbindRuntime(connectionID uint64) {
	n.mu.Lock()
	delete(n.runtimes, connectionID)
	n.mu.Unlock()
}

func (n *NoticeRuntime) RuntimeFor(connectionID uint64) *sessionio.Runtime {
	n.mu.RLock()
	runtime := n.runtimes[connectionID]
	n.mu.RUnlock()
	return runtime
}

func (n *NoticeRuntime) NotifySessionClosed(id, connectionID uint64, body []byte) {
	if r := n.RuntimeFor(connectionID); r != nil {
		if err := r.NotifyClosed(id, body); err != nil {
			log.Printf("%s connection %d close notice: %v", n.logPrefix, connectionID, err)
			_ = r.Close()
		}
	}
}

func (n *NoticeRuntime) NotifySessionDataChanged(id, connectionID uint64) {
	if r := n.RuntimeFor(connectionID); r != nil {
		if err := r.NotifyDataChanged(id); err != nil {
			log.Printf("%s connection %d data changed: %v", n.logPrefix, connectionID, err)
			_ = r.Close()
		}
	}
}
