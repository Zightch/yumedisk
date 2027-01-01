package sessionio

import (
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

type sessionPhase uint8

const (
	paused sessionPhase = iota
	active
	pausing
	resuming
	renegotiating
)

// Only the read loop begins a transition. Until the writer selects its
// response, new data cannot enter and another control is a protocol error.
func (r *Runtime) startControl(f frameclass.Frame) uint16 {
	h := f.Header
	r.sessionMu.Lock()
	s := r.sessions[h.SessionID]
	if s == nil {
		r.sessionMu.Unlock()
		return proto.StatusSessionUnavailable
	}
	switch {
	case s.phase == active && h.OpCode == proto.OpSessionPause:
		s.phase = pausing
	case s.phase == paused && h.OpCode == proto.OpSessionResume:
		s.phase = resuming
	case s.phase == paused && h.OpCode == proto.OpCompactRenegotiate:
		s.phase = renegotiating
	case s.phase == active && h.OpCode == proto.OpCompactRenegotiate:
		r.sessionMu.Unlock()
		return proto.StatusSessionActive
	default:
		r.sessionMu.Unlock()
		r.failSession(h.SessionID)
		return proto.StatusOK
	}
	r.sessionMu.Unlock()
	r.workerWG.Add(1)
	go func() {
		defer r.workerWG.Done()
		r.runControl(f, s)
	}()
	return proto.StatusOK
}

func (r *Runtime) failSession(id uint64) {
	if !r.CancelSession(id) {
		return
	}
	body := proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonProtocolError)
	payload := proto.BuildNotice(proto.OpSessionCloseNotice, id, body)
	h, _ := proto.ParseHeader(payload)
	_, _ = r.handler.HandleFrame(r.ctx, frameclass.Frame{Header: h, Body: body, Payload: payload})
	if err := r.writer.TryWriteUrgentControl(payload); err != nil {
		r.stop(err)
	}
}

func (r *Runtime) runControl(f frameclass.Frame, s *transportSession) {
	id := f.Header.SessionID
	if f.Header.OpCode == proto.OpSessionPause && !r.waitDrain(s.ctx, &s.forward) {
		return
	}
	response, err := r.handler.HandleFrame(s.ctx, f)
	if s.ctx.Err() != nil {
		return
	}
	h, parseErr := proto.ParseHeader(response)
	if err != nil || parseErr != nil || h.Flags != proto.FlagResponse ||
		h.OpCode != f.Header.OpCode || h.SessionID != id || h.RequestID != f.Header.RequestID {
		r.failSession(id)
		return
	}
	if h.OpCode == proto.OpSessionPause && h.StatusCode == proto.StatusOK {
		if !r.waitDrain(s.ctx, &s.replies) {
			return
		}
	}
	err = r.writer.Take(s.ctx, response, func() bool {
		r.sessionMu.Lock()
		defer r.sessionMu.Unlock()
		if r.sessions[id] != s || s.ctx.Err() != nil {
			return false
		}
		s.phase = paused
		if h.StatusCode == proto.StatusOK && h.OpCode == proto.OpSessionResume {
			s.phase = active
		}
		return true
	})
	if err != nil && s.ctx.Err() == nil {
		r.stop(err)
	}
}
