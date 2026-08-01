package gateway

import (
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
)

// MapSessionErrorStatus is the shared session-to-wire status mapping used by
// both the embedded whole backend and the remote storer link handler.
func MapSessionErrorStatus(err error) uint16 {
	switch err {
	case session.ErrSessionUnavailable:
		return proto.StatusSessionUnavailable
	case session.ErrSessionOpenRejected:
		return proto.StatusSessionOpenRejected
	case session.ErrReadOnly:
		return proto.StatusIOReadOnly
	case session.ErrIOLimit:
		return proto.StatusIOLarge
	case session.ErrOutOfRange:
		return proto.StatusIOOutOfRange
	case session.ErrIOFailed:
		return proto.StatusIOFailed
	default:
		return proto.StatusIOFailed
	}
}
