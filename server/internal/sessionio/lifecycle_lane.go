package sessionio

import (
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/writer"
)

func (r *Runtime) runLifecycleLane(payloads <-chan controlFrame) {
	for {
		select {
		case <-r.done:
			return
		case frame := <-payloads:
			r.metrics.observeControlHandlerStart(frame.readAt, time.Now())
			sessionID, isClose := frame.frame.Header.SessionID, frame.frame.Header.OpCode == proto.OpSessionCloseNotice && frame.frame.Header.Flags == proto.FlagNotice
			response, err := r.handleFrame(frame.frame)
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil {
				if err := r.writer.WriteResponsePayload(response); err != nil {
					r.stop(err)
					return
				}
				if writer.IsUrgentControlPayload(response) {
					r.metrics.observeControlResponseEnqueued(frame.readAt, time.Now())
				}
			}
			if isClose {
				r.finishSessionClose(sessionID)
			}
		}
	}
}
