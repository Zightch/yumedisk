package sessionio

import (
	"time"

	"yumedisk/server/internal/sessionio/writer"
)

func (r *Runtime) runLane(payloads <-chan controlFrame) {
	for {
		select {
		case <-r.done:
			return
		case frame := <-payloads:
			r.metrics.observeControlHandlerStart(frame.readAt, time.Now())
			response, err := r.handleFrame(frame.frame)
			if err != nil {
				r.stop(err)
				return
			}
			if response == nil {
				continue
			}
			if err := r.writer.WriteResponsePayload(response); err != nil {
				r.stop(err)
				return
			}
			if writer.IsUrgentControlPayload(response) {
				r.metrics.observeControlResponseEnqueued(frame.readAt, time.Now())
			}
		}
	}
}
