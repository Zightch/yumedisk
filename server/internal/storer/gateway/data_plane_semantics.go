package gateway

import (
	"context"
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

func (p *SessionDataPlane) Open(connectionID uint64, compactVersions []uint16) (session.OpenResult, error) {
	serverVersions := proto.ServerCompactVersions(p.dataPlaneConfig)
	selected, warning, err := proto.SelectCompactVersion(compactVersions, serverVersions)
	if err != nil {
		return session.OpenResult{}, session.ErrCompactVersionMismatch
	}
	record, err := p.sessions.Open(connectionID)
	if err != nil {
		return session.OpenResult{}, err
	}
	if !p.sessions.SetCompactVersion(record.ID, selected) {
		p.sessions.Close(record.ID)
		return session.OpenResult{}, session.ErrSessionUnavailable
	}
	return session.OpenResult{
		SessionID:              record.ID,
		SelectedCompactVersion: selected,
		ServerCompactVersions:  serverVersions,
		Warning:                warning,
	}, nil
}

func (p *SessionDataPlane) RoundTrip(sessionID uint64, opCode uint8, body []byte) (uint16, []byte) {
	status, responseBody, _ := p.RoundTripContext(context.Background(), sessionID, opCode, body)
	return status, responseBody
}

func (p *SessionDataPlane) RoundTripContext(ctx context.Context, sessionID uint64, opCode uint8, body []byte) (uint16, []byte, error) {
	if err := ctx.Err(); err != nil {
		return proto.StatusSessionUnavailable, nil, err
	}
	switch opCode {
	case proto.OpSessionDescribe:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil, nil
		}
		if len(body) != 0 {
			return proto.StatusBadBody, nil, nil
		}
		metadata, err := p.sessions.Describe(sessionID)
		if err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		if err := ctx.Err(); err != nil {
			return proto.StatusSessionUnavailable, nil, err
		}
		return proto.StatusOK, proto.BuildSessionDescribeResponseBody(
			metadata.DiskSizeBytes,
			metadata.ReadOnly,
			metadata.BackendID,
		), nil
	case proto.OpReadAt:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil, nil
		}
		offset, length, err := proto.ParseReadBody(body)
		if err != nil {
			return proto.StatusBadBody, nil, nil
		}
		compactVersion, err := p.sessions.CompactVersion(sessionID)
		if err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		data, err := p.sessions.ReadContext(ctx, sessionID, offset, length)
		if err != nil {
			if ctx.Err() != nil {
				return proto.StatusSessionUnavailable, nil, ctx.Err()
			}
			return MapSessionErrorStatus(err), nil, nil
		}
		responseBody, err := proto.BuildReadResponseBodyForVersion(data, compactVersion, p.dataPlaneConfig)
		if err != nil {
			return proto.StatusSessionUnavailable, nil, nil
		}
		return proto.StatusOK, responseBody, nil
	case proto.OpWriteAt:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil, nil
		}
		compactVersion, err := p.sessions.CompactVersion(sessionID)
		if err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		offset, _, data, err := proto.ParseReadWriteBodyForVersion(body, compactVersion)
		if err != nil {
			return proto.StatusBadBody, nil, nil
		}
		if err := p.sessions.WriteContext(ctx, sessionID, offset, data); err != nil {
			if ctx.Err() != nil {
				return proto.StatusSessionUnavailable, nil, ctx.Err()
			}
			return MapSessionErrorStatus(err), nil, nil
		}
		return proto.StatusOK, nil, nil
	default:
		return proto.StatusUnsupportedOp, nil, nil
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
