package sessionio

type sessionCloseState struct {
	done   chan struct{}
	closed bool
}

func (r *Runtime) beginSessionClose(sessionID uint64) {
	if sessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	if _, ok := r.closeBarriers[sessionID]; !ok {
		r.closeBarriers[sessionID] = &sessionCloseState{done: make(chan struct{})}
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) sessionCloseBarrier(sessionID uint64) <-chan struct{} {
	r.barrierMu.Lock()
	state := r.closeBarriers[sessionID]
	r.barrierMu.Unlock()
	if state == nil {
		return nil
	}
	return state.done
}

func (r *Runtime) sessionCloseStarted(sessionID uint64) bool {
	r.barrierMu.Lock()
	_, started := r.closeBarriers[sessionID]
	r.barrierMu.Unlock()
	return started
}

func (r *Runtime) sessionClosed(sessionID uint64) bool {
	r.barrierMu.Lock()
	state := r.closeBarriers[sessionID]
	closed := state != nil && state.closed
	r.barrierMu.Unlock()
	return closed
}

func (r *Runtime) finishSessionClose(sessionID uint64) {
	r.barrierMu.Lock()
	state, ok := r.closeBarriers[sessionID]
	if ok && !state.closed {
		state.closed = true
		close(state.done)
	}
	r.barrierMu.Unlock()
}
