package lane

import (
	"time"

	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

// RunLifecycle consumes lifecycle frames one at a time until the runtime stops.
// A session close notice releases its close barrier after the handler and
// response have completed.
func RunLifecycle(runtime LifecycleRuntime, frames <-chan Frame) {
	for {
		select {
		case <-runtime.Done():
			return
		case control := <-frames:
			runtime.ObserveControlHandlerStart(control.ReadAt, time.Now())
			sessionID, isClose := closeNotice(control.Frame)
			response, err := runtime.HandleFrame(control.Frame)
			// Session-scoped failures (for example a pause that could not
			// drain in time) only reject that session; the handler still
			// returns the error response to enqueue. Everything else is
			// treated as fatal to the connection.
			if err != nil && !serversession.IsSessionScoped(err) {
				runtime.Stop(err)
				return
			}
			if response != nil {
				if err := runtime.WriteResponsePayload(response); err != nil {
					runtime.Stop(err)
					return
				}
				if writer.IsUrgentControlPayload(response) {
					runtime.ObserveControlResponseEnqueued(control.ReadAt, time.Now())
				}
			}
			if isClose {
				runtime.FinishSessionClose(sessionID)
			}
		}
	}
}

func closeNotice(frame frameclass.Frame) (uint64, bool) {
	header := frame.Header
	return header.SessionID, header.OpCode == proto.OpSessionCloseNotice && header.Flags == proto.FlagNotice
}
