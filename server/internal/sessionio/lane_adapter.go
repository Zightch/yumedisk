package sessionio

import (
	"time"

	"yumedisk/server/internal/sessionio/frameclass"
)

// laneAdapter narrows a Runtime to the capabilities the lane package consumes.
// Keeping it private preserves the Runtime public API.
type laneAdapter struct {
	runtime *Runtime
}

func (a laneAdapter) Done() <-chan struct{} { return a.runtime.done }

func (a laneAdapter) HandleFrame(frame frameclass.Frame) ([]byte, error) {
	return a.runtime.handleFrame(frame)
}

func (a laneAdapter) WriteResponsePayload(payload []byte) error {
	a.runtime.registerOpen(payload)
	return a.runtime.writer.WriteResponsePayload(payload)
}

func (a laneAdapter) Stop(err error) { a.runtime.stop(err) }

func (a laneAdapter) ObserveControlHandlerStart(readAt, startedAt time.Time) {
	a.runtime.metrics.observeControlHandlerStart(readAt, startedAt)
}

func (a laneAdapter) ObserveControlResponseEnqueued(readAt, enqueuedAt time.Time) {
	a.runtime.metrics.observeControlResponseEnqueued(readAt, enqueuedAt)
}

func (a laneAdapter) FinishSessionClose(sessionID uint64) {
	a.runtime.finishSessionClose(sessionID)
}
