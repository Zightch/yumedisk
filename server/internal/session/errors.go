package session

import (
	"errors"
	"time"
)

var (
	ErrSessionUnavailable     = errors.New("session unavailable")
	ErrSessionOpenRejected    = errors.New("session open rejected")
	ErrSessionPaused          = errors.New("session is paused")
	ErrSessionActive          = errors.New("session is active")
	ErrCompactVersionMismatch = errors.New("compact version mismatch")
	ErrBadBody                = errors.New("session body malformed")
	ErrIOLimit                = errors.New("io limit exceeded")
	ErrOutOfRange             = errors.New("io out of range")
	ErrReadOnly               = errors.New("session is read only")
	ErrIOFailed               = errors.New("io failed")
)

// PauseDrainTimeout bounds how long a pause acknowledgement waits for already
// admitted data tasks to enqueue their responses.
const PauseDrainTimeout = 4 * time.Second
