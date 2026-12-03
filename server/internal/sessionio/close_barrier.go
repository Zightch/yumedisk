package sessionio

type sessionCloseState struct {
	done     chan struct{}
	closed   bool
	released bool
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
	if ok {
		if !state.closed {
			state.closed = true
			close(state.done)
		}
		if state.released {
			delete(r.closeBarriers, sessionID)
		}
	}
	r.barrierMu.Unlock()
}

// releaseSessionClose drops the barrier once the session has no data tasks
// left. If the close handler is still running, the entry stays so data keeps
// waiting, and finishSessionClose removes it after closing done.
func (r *Runtime) releaseSessionClose(sessionID uint64) {
	if sessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	state, ok := r.closeBarriers[sessionID]
	switch {
	case !ok:
	case state.closed:
		delete(r.closeBarriers, sessionID)
	default:
		state.released = true
	}
	r.barrierMu.Unlock()
}
