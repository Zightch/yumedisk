package sessionio

import (
	"context"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

type controlFrame struct {
	Frame      frameclass.Frame
	ReadAt     time.Time
	priorClose <-chan struct{}
	closed     chan struct{}
}

// Only the read loop updates lastClose. The close lane is FIFO, so its
// latest completion also covers all preceding closes.
type controlLanes struct {
	heartbeats, lifecycle, closes chan controlFrame
	describes                     chan struct{}
	lastClose                     <-chan struct{}
}

func (r *Runtime) startControlLanes() *controlLanes {
	lanes := &controlLanes{
		heartbeats: make(chan controlFrame, heartbeatLaneCapacity),
		lifecycle:  make(chan controlFrame, lifecycleLaneCapacity),
		closes:     make(chan controlFrame, lifecycleLaneCapacity),
		describes:  make(chan struct{}, describeCapacity),
	}
	for _, lane := range []chan controlFrame{lanes.heartbeats, lanes.lifecycle, lanes.closes} {
		r.workerWG.Add(1)
		go func(frames <-chan controlFrame) {
			defer r.workerWG.Done()
			r.runControlLane(frames)
		}(lane)
	}
	return lanes
}

func (r *Runtime) enqueueControl(c frameclass.ClassifiedFrame, lanes *controlLanes) {
	work := controlFrame{Frame: c.Frame, ReadAt: time.Now()}
	target := lanes.lifecycle
	h := c.Frame.Header
	switch {
	case c.Lane == frameclass.FrameLaneHeartbeat:
		target = lanes.heartbeats
	case h.OpCode == proto.OpSessionCloseNotice:
		if !r.CancelSession(h.SessionID) {
			return
		}
		target = lanes.closes
		work.closed = make(chan struct{})
		lanes.lastClose = work.closed
	case h.OpCode == proto.OpSessionOpen:
		work.priorClose = lanes.lastClose
		lanes.lastClose = nil
	}
	r.metrics.observeControlRead()
	select {
	case target <- work:
	case <-r.ctx.Done():
	}
}

// Close does not queue behind a blocked auth/Open. A subsequent Open must
// still follow all earlier closes; the close lane executes them in FIFO order.
func (r *Runtime) runControlLane(frames <-chan controlFrame) {
	for {
		select {
		case <-r.ctx.Done():
			return
		case c := <-frames:
			if c.priorClose != nil {
				select {
				case <-c.priorClose:
				case <-r.ctx.Done():
					return
				}
			}
			r.handleControlFrame(r.ctx, c)
			if c.closed != nil {
				close(c.closed)
			}
		}
	}
}

// Describe has no lifecycle side effects. Bind it to the original session,
// not the shared auth/open lane, so a stalled RPC can be cancelled by Close.
func (r *Runtime) startDescribe(f frameclass.Frame, slots chan struct{}) uint16 {
	ctx := r.sessionContext(f.Header.SessionID)
	if ctx == nil {
		return proto.StatusSessionUnavailable
	}
	c := controlFrame{Frame: f, ReadAt: time.Now()}
	r.metrics.observeControlRead()
	select {
	case slots <- struct{}{}:
		r.workerWG.Add(1)
		go func() {
			defer func() {
				<-slots
				r.workerWG.Done()
			}()
			r.handleControlFrame(ctx, c)
		}()
	case <-ctx.Done():
	}
	return proto.StatusOK
}

func (r *Runtime) handleControlFrame(ctx context.Context, c controlFrame) {
	if ctx.Err() != nil {
		return
	}
	r.metrics.observeControlHandlerStart(c.ReadAt, time.Now())
	response, err := r.handler.HandleFrame(ctx, c.Frame)
	if ctx.Err() != nil {
		return
	}
	if err != nil && !session.IsSessionScoped(err) {
		r.stop(err)
		return
	}
	if response == nil {
		return
	}
	var beforeWrite func() bool
	if c.Frame.Header.OpCode == proto.OpSessionOpen {
		// Publish only at the ordered writer boundary. If termination won
		// the race, never expose an already detached session to the peer.
		beforeWrite = func() bool {
			if !r.registerOpen(response) {
				copy(response, proto.BuildErrorResponse(c.Frame.Header, proto.StatusSessionUnavailable))
			}
			return true
		}
	}
	urgent := writer.IsUrgentControlPayload(response)
	if err := r.writer.Take(ctx, response, beforeWrite); err != nil {
		if ctx.Err() != nil {
			return
		}
		r.stop(err)
		return
	}
	if urgent {
		r.metrics.observeControlResponseEnqueued(c.ReadAt, time.Now())
	}
}
