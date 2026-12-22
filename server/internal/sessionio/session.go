package sessionio

import (
	"context"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

// The receive loop owns admission. Workers keep the original session even
// after it has been removed from the active table. sessionMu protects both
// counters and control state; the scheduler owns execution order separately.
type transportSession struct {
	ctx              context.Context
	cancel           context.CancelFunc
	phase            sessionPhase
	forward, replies drain
}

// A pause is the only waiter and stops admission before observing either drain.
type drain struct {
	pending int
	idle    chan struct{}
}

func (r *Runtime) complete(d *drain) {
	r.sessionMu.Lock()
	d.pending--
	if d.pending == 0 && d.idle != nil {
		close(d.idle)
		d.idle = nil
	}
	r.sessionMu.Unlock()
}

func (r *Runtime) waitDrain(ctx context.Context, d *drain) bool {
	r.sessionMu.Lock()
	if d.pending == 0 {
		r.sessionMu.Unlock()
		return ctx.Err() == nil
	}
	d.idle = make(chan struct{})
	idle := d.idle
	r.sessionMu.Unlock()
	select {
	case <-idle:
		return ctx.Err() == nil
	case <-ctx.Done():
		return false
	}
}

// A route can disappear between the Open handler and response publication.
// Serialize registration with CancelSession and recheck the mapping here.
func (r *Runtime) registerOpen(payload []byte) bool {
	h, err := proto.ParseHeader(payload)
	if err != nil || h.OpCode != proto.OpSessionOpen || h.StatusCode != proto.StatusOK || h.SessionID == 0 {
		return true
	}
	r.sessionMu.Lock()
	defer r.sessionMu.Unlock()
	if r.ctx.Err() != nil || r.sessions[h.SessionID] != nil {
		return false
	}
	if r.sessionOwnership != nil && !r.sessionOwnership(h.SessionID) {
		return false
	}
	ctx, cancel := context.WithCancel(r.ctx)
	r.sessions[h.SessionID] = &transportSession{ctx: ctx, cancel: cancel, phase: paused}
	return true
}

// Removing the live object is the close decision. No tombstone is needed:
// stale notifications can only observe an absent session.
func (r *Runtime) CancelSession(id uint64) bool {
	r.sessionMu.Lock()
	defer r.sessionMu.Unlock()
	s := r.sessions[id]
	if s == nil {
		return false
	}
	delete(r.sessions, id)
	s.cancel()
	r.writer.DropQueuedNormalPayload(proto.BuildNotice(proto.OpSessionDataChangedNotice, id, nil))
	return true
}

func (r *Runtime) NotifyDataChanged(id uint64) error {
	r.sessionMu.Lock()
	defer r.sessionMu.Unlock()
	if r.sessions[id] == nil {
		return nil
	}
	return r.writer.TryWritePayload(proto.BuildNotice(proto.OpSessionDataChangedNotice, id, nil))
}

func (r *Runtime) NotifyClosed(id uint64, body []byte) error {
	if !r.CancelSession(id) {
		return nil
	}
	return r.writer.TryWriteUrgentControl(proto.BuildNotice(proto.OpSessionCloseNotice, id, body))
}

func (r *Runtime) admit(f *frameclass.Frame) (*transportSession, uint16) {
	r.sessionMu.Lock()
	defer r.sessionMu.Unlock()
	s := r.sessions[f.Header.SessionID]
	if s == nil {
		return nil, proto.StatusSessionUnavailable
	}
	if s.phase != active {
		return nil, proto.StatusSessionPaused
	}
	f.AdmittedBeforePause = true
	s.replies.pending++
	if r.profile == frameclass.ClientFacingProfile {
		s.forward.pending++
		// Forward and its caller run synchronously on the same worker.
		sent := false
		f.Enqueued = func() {
			if !sent {
				sent = true
				r.complete(&s.forward)
			}
		}
	}
	return s, proto.StatusOK
}

func (r *Runtime) sessionContext(id uint64) context.Context {
	r.sessionMu.Lock()
	defer r.sessionMu.Unlock()
	if s := r.sessions[id]; s != nil {
		return s.ctx
	}
	return nil
}
