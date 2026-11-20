package sessionstatus

import (
	"errors"
	"testing"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
)

func TestSessionErrorStatusTableMapsBothDirections(t *testing.T) {
	t.Parallel()

	cases := []struct {
		err    error
		status uint16
	}{
		{session.ErrSessionUnavailable, proto.StatusSessionUnavailable},
		{session.ErrSessionOpenRejected, proto.StatusSessionOpenRejected},
		{session.ErrSessionPaused, proto.StatusSessionPaused},
		{session.ErrSessionActive, proto.StatusSessionActive},
		{session.ErrCompactVersionMismatch, proto.StatusCompressionVersionMismatch},
		{session.ErrReadOnly, proto.StatusIOReadOnly},
		{session.ErrIOLimit, proto.StatusIOLarge},
		{session.ErrOutOfRange, proto.StatusIOOutOfRange},
		{session.ErrIOFailed, proto.StatusIOFailed},
	}
	for _, test := range cases {
		if got := StatusForError(test.err); got != test.status {
			t.Fatalf("StatusForError(%v) = %#x, want %#x", test.err, got, test.status)
		}
		if got := ErrorForStatus(test.status); got != test.err {
			t.Fatalf("ErrorForStatus(%#x) = %v, want %v", test.status, got, test.err)
		}
	}

	if got := StatusForError(errors.New("unknown")); got != proto.StatusIOFailed {
		t.Fatalf("unknown error status = %#x, want IOFailed", got)
	}
	if got := ErrorForStatus(0xFFFF); got != session.ErrSessionUnavailable {
		t.Fatalf("unknown status error = %v, want session unavailable", got)
	}
}
