package client

import (
	"log"
	"sync"

	clientsession "yumedisk/server/internal/gateway/client/session"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/writer"
)

// RuntimeIndex is the single connection-id to transport-runtime index. The
// standalone gateway and the whole storer both bind into the same component,
// and the handler reads runtimes through it instead of keeping a second map.
type RuntimeIndex interface {
	BindRuntime(connectionID uint64, runtime *sessionio.Runtime)
	UnbindRuntime(connectionID uint64)
	RuntimeFor(connectionID uint64) *sessionio.Runtime
}

// NoticeRuntime owns the per-connection write gate and the connection index
// used by the session close and data-changed notices.
type NoticeRuntime struct {
	logPrefix string
	gate      *writer.NoticeGate

	mu       sync.RWMutex
	runtimes map[uint64]*sessionio.Runtime
}

var (
	_ clientsession.CloseNotifier       = (*NoticeRuntime)(nil)
	_ clientsession.DataChangedNotifier = (*NoticeRuntime)(nil)
	_ RuntimeIndex                      = (*NoticeRuntime)(nil)
)

func NewNoticeRuntime(logPrefix string) *NoticeRuntime {
	return &NoticeRuntime{
		logPrefix: logPrefix,
		gate:      writer.NewNoticeGate(),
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

func (n *NoticeRuntime) ResetConnection(connectionID uint64) {
	n.gate.ResetConnection(connectionID)
}

func (n *NoticeRuntime) NotifySessionClosed(sessionID uint64, clientConnectionID uint64, body []byte) {
	var runtime *sessionio.Runtime
	dataChanged := proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil)
	err := n.gate.SendClosed(writer.NoticeKey{
		ConnectionID: clientConnectionID,
		SessionID:    sessionID,
	}, func() error {
		runtime = n.RuntimeFor(clientConnectionID)
		if runtime == nil {
			return nil
		}
		runtime.DropQueuedNormalPayload(dataChanged)
		return runtime.TryWriteUrgentControl(proto.BuildNotice(
			proto.OpSessionCloseNotice,
			sessionID,
			body,
		))
	})
	if err != nil && runtime != nil {
		log.Printf("%s connection %d close notice failed: %v", n.logPrefix, clientConnectionID, err)
		_ = runtime.Close()
	}
}

func (n *NoticeRuntime) NotifySessionDataChanged(sessionID uint64, clientConnectionID uint64) {
	var runtime *sessionio.Runtime
	err := n.gate.SendDataChanged(writer.NoticeKey{
		ConnectionID: clientConnectionID,
		SessionID:    sessionID,
	}, func() error {
		runtime = n.RuntimeFor(clientConnectionID)
		if runtime == nil {
			return nil
		}
		return runtime.TryWritePayload(proto.BuildNotice(
			proto.OpSessionDataChangedNotice,
			sessionID,
			nil,
		))
	})
	if err != nil && runtime != nil {
		log.Printf("%s connection %d data-changed notice failed: %v", n.logPrefix, clientConnectionID, err)
		_ = runtime.Close()
	}
}
