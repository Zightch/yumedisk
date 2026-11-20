// Package lane consumes classified control frames for one connection runtime.
// Each lane depends on a narrow interface over the runtime capabilities it
// needs, so the runtime retains ownership of connection state, metrics and
// shutdown.
package lane

import (
	"time"

	"yumedisk/server/internal/sessionio/frameclass"
)

// Frame is one classified control frame plus the time it was read from the
// connection. ReadAt feeds the runtime control-frame metrics.
type Frame struct {
	Frame  frameclass.Frame
	ReadAt time.Time
}

// HeartbeatRuntime is the capability set the heartbeat lane consumes.
type HeartbeatRuntime interface {
	Done() <-chan struct{}
	HandleFrame(frame frameclass.Frame) ([]byte, error)
	WriteResponsePayload(payload []byte) error
	Stop(err error)
	ObserveControlHandlerStart(readAt, startedAt time.Time)
	ObserveControlResponseEnqueued(readAt, enqueuedAt time.Time)
}

// LifecycleRuntime adds the close-barrier release the lifecycle lane performs
// after handling a session close notice.
type LifecycleRuntime interface {
	HeartbeatRuntime
	FinishSessionClose(sessionID uint64)
}
