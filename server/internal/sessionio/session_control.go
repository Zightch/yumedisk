package sessionio

import (
	"context"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

// Each successful Open owns one cancellation scope. The read loop decides
// admission before scheduling work. Only the writer may commit a transition.
type sessionControl struct {
	ctx    context.Context
	cancel context.CancelFunc
	paused bool
	busy   bool
}

func (r *Runtime) registerOpen(payload []byte) {
	h, err := proto.ParseHeader(payload)
	if err != nil || h.OpCode != proto.OpSessionOpen || h.StatusCode != proto.StatusOK || h.SessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	defer r.barrierMu.Unlock()
	ctx, cancel := context.WithCancel(r.ctx)
	r.sessions[h.SessionID] = &sessionControl{ctx: ctx, cancel: cancel, paused: true}
}

func (r *Runtime) CancelSession(id uint64) {
	r.barrierMu.Lock()
	if s := r.sessions[id]; s != nil {
		s.cancel()
		delete(r.sessions, id)
		r.releaseDataIdleLocked(id)
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) dataAdmission(id uint64) (context.Context, bool) {
	r.barrierMu.Lock()
	defer r.barrierMu.Unlock()
	if s := r.sessions[id]; s != nil {
		return s.ctx, !s.paused
	}
	// Unknown sessions are rejected by the ownership check in the handler.
	return r.ctx, true
}

// Run at most one control per opened session, off the shared lifecycle lane.
// A blocked upstream Pause must not hold up Close or another session.
func (r *Runtime) startControl(f frameclass.Frame) bool {
	h := f.Header
	r.barrierMu.Lock()
	s := r.sessions[h.SessionID]
	if s == nil {
		r.barrierMu.Unlock()
		return false
	}
	if s.busy || h.OpCode == proto.OpSessionPause && s.paused || h.OpCode == proto.OpSessionResume && !s.paused {
		r.barrierMu.Unlock()
		r.failSession(h.SessionID)
		return true
	}
	if h.OpCode == proto.OpSessionPause {
		s.paused = true
	}
	s.busy = true
	r.barrierMu.Unlock()
	go r.runControl(f, s)
	return true
}

func (r *Runtime) failSession(id uint64) {
	r.CancelSession(id)
	body := proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonProtocolError)
	payload := proto.BuildNotice(proto.OpSessionCloseNotice, id, body)
	h, _ := proto.ParseHeader(payload)
	_, _ = r.handleFrame(frameclass.Frame{Header: h, Body: body, Payload: payload})
	if err := r.writer.WriteUrgentControl(payload); err != nil {
		r.stop(err)
	}
}

func (r *Runtime) runControl(f frameclass.Frame, s *sessionControl) {
	id := f.Header.SessionID
	response, err := r.handleFrameContext(s.ctx, f)
	if s.ctx.Err() != nil {
		return
	}
	h, parseErr := proto.ParseHeader(response)
	if err != nil || parseErr != nil {
		r.failSession(id)
		return
	}
	if h.OpCode == proto.OpSessionPause && h.StatusCode == proto.StatusOK {
		if !r.waitSessionDataIdle(s.ctx, id) {
			return
		}
	}
	err = r.writer.WriteSessionControl(s.ctx, response, func() bool {
		r.barrierMu.Lock()
		defer r.barrierMu.Unlock()
		if r.sessions[id] != s {
			return false
		}
		s.busy = false
		if h.StatusCode == proto.StatusOK && h.OpCode == proto.OpSessionResume {
			s.paused = false
		}
		return true
	})
	if err != nil && s.ctx.Err() == nil {
		r.stop(err)
	}
}
