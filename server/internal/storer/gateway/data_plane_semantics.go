package gateway

import (
	"context"
	"log"
	"yumedisk/server/internal/sessionio/frameclass"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionstatus"
	storersession "yumedisk/server/internal/storer/session"
)

// SessionDataPlane owns session-level body validation, storage operations and
// response-body semantics shared by local and remote route boundaries.
type SessionDataPlane struct {
	sessions        *storersession.Service
	dataPlaneConfig proto.DataPlaneConfig
}

func NewSessionDataPlane(sessions *storersession.Service, dataPlaneConfig ...proto.DataPlaneConfig) *SessionDataPlane {
	config := proto.DefaultDataPlaneConfig()
	if len(dataPlaneConfig) > 0 {
		config = dataPlaneConfig[0]
	}
	return &SessionDataPlane{sessions: sessions, dataPlaneConfig: config}
}

func (p *SessionDataPlane) Open(connectionID uint64) (session.OpenResult, error) {
	record, err := p.sessions.Open(connectionID)
	if err != nil {
		return session.OpenResult{}, err
	}
	log.Printf("session open: session=%d paused v0", record.ID)
	return session.OpenResult{SessionID: record.ID}, nil
}

// Renegotiate is only valid while paused. It selects the version both sides
// share and installs it before the response is sent.
func (p *SessionDataPlane) Renegotiate(sessionID uint64, clientVersions []uint16) (uint16, []uint16, uint8, error) {
	paused, err := p.sessions.Paused(sessionID)
	if err != nil {
		return 0, nil, 0, err
	}
	if !paused {
		return 0, nil, 0, session.ErrSessionActive
	}
	serverVersions := proto.ServerCompactVersions(p.dataPlaneConfig)
	selected, warning, err := proto.SelectCompactVersion(clientVersions, serverVersions)
	if err != nil {
		return 0, nil, 0, session.ErrCompactVersionMismatch
	}
	if !p.sessions.SetCompactVersion(sessionID, selected) {
		return 0, nil, 0, session.ErrSessionUnavailable
	}
	log.Printf("compact renegotiate: session=%d client=%v server=%v selected=%d warning=%d", sessionID, clientVersions, serverVersions, selected, warning)
	return selected, serverVersions, warning, nil
}

func (p *SessionDataPlane) Execute(ctx context.Context, sessionID uint64, request frameclass.Frame) (uint16, []byte, error) {
	opCode, body := request.Header.OpCode, request.Body

	if err := ctx.Err(); err != nil {
		return proto.StatusSessionUnavailable, nil, err
	}
	switch opCode {
	case proto.OpSessionPause:
		if err := p.sessions.Pause(sessionID); err != nil {
			return sessionstatus.StatusForError(err), nil, nil
		}
		return proto.StatusOK, nil, nil
	case proto.OpSessionResume:
		if err := p.sessions.Resume(sessionID); err != nil {
			return sessionstatus.StatusForError(err), nil, nil
		}
		return proto.StatusOK, nil, nil
	case proto.OpCompactRenegotiate:
		// The frame classifier already validated the body; only decode it here.
		versions, _ := proto.ParseCompactVersions(body)
		selected, serverVersions, warning, err := p.Renegotiate(sessionID, versions)
		if err != nil {
			return sessionstatus.StatusForError(err), nil, nil
		}
		return proto.StatusOK, proto.BuildCompactRenegotiateResponseBody(selected, serverVersions, warning), nil
	case proto.OpSessionDescribe:
		metadata, err := p.sessions.Describe(sessionID)
		if err != nil {
			return sessionstatus.StatusForError(err), nil, nil
		}
		if err := ctx.Err(); err != nil {
			return proto.StatusSessionUnavailable, nil, err
		}
		return proto.StatusOK, proto.BuildSessionDescribeResponseBody(
			metadata.DiskSizeBytes,
			metadata.ReadOnly,
			metadata.BackendID,
		), nil
	case proto.OpReadAt, proto.OpWriteAt:
		op, err := p.sessions.BeginIO(sessionID, request.AdmittedBeforePause)
		if err != nil {
			return sessionstatus.StatusForError(err), nil, nil
		}
		defer op.Release()
		response, err := p.executeIO(ctx, &op, request)
		if ctx.Err() != nil {
			return proto.StatusSessionUnavailable, nil, ctx.Err()
		}
		if err != nil {
			return sessionstatus.StatusForError(err), nil, nil
		}
		return proto.StatusOK, response, nil
	default:
		return proto.StatusUnsupportedOp, nil, nil
	}
}

func (p *SessionDataPlane) executeIO(ctx context.Context, op *storersession.IO, request frameclass.Frame) ([]byte, error) {
	if request.Header.OpCode == proto.OpWriteAt {
		wireWritePayload.Add(int64(len(request.Body)))
		offset, length, data, err := proto.ParseReadWriteBodyForVersion(request.Body, op.Version())
		if err != nil {
			return nil, session.ErrBadBody
		}
		wireWriteRaw.Add(int64(length))
		return nil, op.Write(ctx, offset, data)
	}
	offset, length, err := proto.ParseReadBody(request.Body)
	if err != nil {
		return nil, session.ErrBadBody
	}
	wireReadRaw.Add(int64(length))
	data, err := op.Read(ctx, offset, length)
	if err != nil {
		return nil, err
	}
	body, err := proto.BuildReadResponseBodyForVersion(data, op.Version(), p.dataPlaneConfig, request.BandwidthGbps)
	if err != nil {
		return nil, session.ErrSessionUnavailable
	}
	wireReadPayload.Add(int64(len(body)))
	return body, nil
}

func (p *SessionDataPlane) Close(sessionID uint64) error {
	p.sessions.Close(sessionID)
	return nil
}
