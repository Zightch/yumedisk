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
	// Wake any WaitSessionDataIdle caller. A close that starts while admitted
	// data is still pending must not wait for that data to drain: the close
	// notice is queued on the same lifecycle lane as the renegotiate that is
	// waiting, and not-yet-started data tasks block on this close barrier.
	// The waiter re-checks the close state before reporting idle.
	r.releaseDataIdleLocked(sessionID)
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
		// A close with no admitted data tasks never reaches the scheduler
		// release path, so drop the entry here. If tasks are still in flight,
		// the entry stays and completeSessionDataTask removes it once the
		// count reaches zero; their waiters keep the done channel either way.
		if r.dataPending[sessionID] == 0 {
			delete(r.closeBarriers, sessionID)
		}
	}
	r.barrierMu.Unlock()
}

// admitSessionDataTask records a data frame of sessionID entering the data
// pipeline. The count is tracked separately from closeBarriers because a
// close notice can be read after the data frame was admitted but before the
// scheduler has seen it.
func (r *Runtime) admitSessionDataTask(sessionID uint64) {
	if sessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	r.dataPending[sessionID]++
	r.barrierMu.Unlock()
}

// completeSessionDataTask records one admitted data task finishing. The
// barrier is released when the last task is gone: immediately if the close
// handler already finished, otherwise finishSessionClose removes it.
func (r *Runtime) completeSessionDataTask(sessionID uint64) {
	if sessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	pending := r.dataPending[sessionID]
	switch {
	case pending > 1:
		r.dataPending[sessionID] = pending - 1
	case pending == 1:
		delete(r.dataPending, sessionID)
		r.releaseSessionCloseLocked(sessionID)
		r.releaseDataIdleLocked(sessionID)
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) releaseDataIdleLocked(sessionID uint64) {
	if idle, ok := r.dataIdleWaiters[sessionID]; ok {
		close(idle)
		delete(r.dataIdleWaiters, sessionID)
	}
}

func (r *Runtime) releaseSessionCloseLocked(sessionID uint64) {
	state, ok := r.closeBarriers[sessionID]
	if ok && state.closed {
		delete(r.closeBarriers, sessionID)
	}
}

// markSessionPauseSeen records that the read loop has classified a
// SessionPause (or Resume) frame for the session. Data frames read after that
// point are "after pause" and are rejected while the session stays paused;
// frames read earlier stay admitted and may run after the pause flag is set.
func (r *Runtime) markSessionPauseSeen(sessionID uint64, seen bool) {
	if sessionID == 0 {
		return
	}
	r.barrierMu.Lock()
	if seen {
		r.pauseSeen[sessionID] = true
	} else {
		delete(r.pauseSeen, sessionID)
	}
	r.barrierMu.Unlock()
}

func (r *Runtime) sessionPauseSeen(sessionID uint64) bool {
	r.barrierMu.Lock()
	seen := r.pauseSeen[sessionID]
	r.barrierMu.Unlock()
	return seen
}
