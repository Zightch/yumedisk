package lane

import (
	"time"

	"yumedisk/server/internal/sessionio/writer"
)

// RunHeartbeat consumes heartbeat frames one at a time until the runtime stops.
func RunHeartbeat(runtime HeartbeatRuntime, frames <-chan Frame) {
	for {
		select {
		case <-runtime.Done():
			return
		case control := <-frames:
			runtime.ObserveControlHandlerStart(control.ReadAt, time.Now())
			response, err := runtime.HandleFrame(control.Frame)
			if err != nil {
				runtime.Stop(err)
				return
			}
			if response == nil {
				continue
			}
			if err := runtime.WriteResponsePayload(response); err != nil {
				runtime.Stop(err)
				return
			}
			if writer.IsUrgentControlPayload(response) {
				runtime.ObserveControlResponseEnqueued(control.ReadAt, time.Now())
			}
		}
	}
}
