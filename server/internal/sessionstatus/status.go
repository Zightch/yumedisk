package sessionstatus

import (
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
)

// entry maps a session error to its wire status. StatusForError and
// ErrorForStatus read the same table so the two directions cannot diverge.
type entry struct {
	err    error
	status uint16
}

var table = []entry{
	{session.ErrSessionUnavailable, proto.StatusSessionUnavailable},
	{session.ErrSessionOpenRejected, proto.StatusSessionOpenRejected},
	{session.ErrSessionPaused, proto.StatusSessionPaused},
	{session.ErrSessionActive, proto.StatusSessionActive},
	{session.ErrCompactVersionMismatch, proto.StatusCompressionVersionMismatch},
	{session.ErrBadBody, proto.StatusBadBody},
	{session.ErrReadOnly, proto.StatusIOReadOnly},
	{session.ErrIOLimit, proto.StatusIOLarge},
	{session.ErrOutOfRange, proto.StatusIOOutOfRange},
	{session.ErrIOFailed, proto.StatusIOFailed},
}

// StatusForError returns the wire status for a session error. Unknown errors
// keep the previous IOFailed result.
func StatusForError(err error) uint16 {
	for _, item := range table {
		if err == item.err {
			return item.status
		}
	}
	return proto.StatusIOFailed
}

// ErrorForStatus returns the session error for a wire status. Unknown statuses
// keep the previous session-unavailable result.
func ErrorForStatus(status uint16) error {
	for _, item := range table {
		if status == item.status {
			return item.err
		}
	}
	return session.ErrSessionUnavailable
}
