package gateway

import (
	"fmt"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
)

// SessionDataPlane owns session-level body validation, storage operations and
// response-body semantics shared by local and remote route boundaries.
type SessionDataPlane struct {
	sessions        *session.Service
	dataPlaneConfig proto.DataPlaneConfig
}

func NewSessionDataPlane(sessions *session.Service, dataPlaneConfig ...proto.DataPlaneConfig) *SessionDataPlane {
	config := proto.DefaultDataPlaneConfig()
	if len(dataPlaneConfig) > 0 {
		config = dataPlaneConfig[0]
	}
	return &SessionDataPlane{sessions: sessions, dataPlaneConfig: config}
}

func (p *SessionDataPlane) Open(connectionID uint64) (session.Record, error) {
	return p.sessions.Open(connectionID)
}

func (p *SessionDataPlane) RoundTrip(sessionID uint64, opCode uint8, body []byte) (uint16, []byte) {
	switch opCode {
	case proto.OpSessionDescribe:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil
		}
		if len(body) != 0 {
			return proto.StatusBadBody, nil
		}
		metadata, err := p.sessions.Describe(sessionID)
		if err != nil {
			return MapSessionErrorStatus(err), nil
		}
		return proto.StatusOK, proto.BuildSessionDescribeResponseBody(
			metadata.DiskSizeBytes,
			metadata.ReadOnly,
			metadata.BackendID,
		)
	case proto.OpReadAt:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil
		}
		offset, length, err := proto.ParseReadBody(body)
		if err != nil {
			return proto.StatusBadBody, nil
		}
		data, err := p.sessions.Read(sessionID, offset, length)
		if err != nil {
			return MapSessionErrorStatus(err), nil
		}
		return proto.StatusOK, proto.BuildReadResponseBodyWithConfig(data, p.dataPlaneConfig)
	case proto.OpWriteAt:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil
		}
		offset, _, data, err := proto.ParseReadWriteBody(body)
		if err != nil {
			return proto.StatusBadBody, nil
		}
		if err := p.sessions.Write(sessionID, offset, data); err != nil {
			return MapSessionErrorStatus(err), nil
		}
		return proto.StatusOK, nil
	default:
		return proto.StatusUnsupportedOp, nil
	}
}

func (p *SessionDataPlane) Close(sessionID uint64, body []byte) error {
	if sessionID == 0 {
		return fmt.Errorf("session close notice requires session id")
	}
	if _, err := proto.ParseSessionCloseNoticeBody(body); err != nil {
		return fmt.Errorf("session close notice body: %w", err)
	}
	p.sessions.Close(sessionID)
	return nil
}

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
