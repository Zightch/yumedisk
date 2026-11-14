package gateway

import (
	"context"
	"fmt"
	"log"
	"os"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/session"
	storersession "yumedisk/server/internal/storer/session"
)

var (
	wireReadPayload  atomic.Int64
	wireReadRaw      atomic.Int64
	wireWritePayload atomic.Int64
	wireWriteRaw     atomic.Int64
)

// 数据面字节统计，只在设置 YUMEDISK_WIRE_STATS 时写文件；用于端到端 A/B。
func StartWireStats(path string) (func(), error) {
	file, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return nil, err
	}
	done := make(chan struct{})
	write := func() {
		_, _ = fmt.Fprintln(file,
			wireReadPayload.Load(), wireReadRaw.Load(),
			wireWritePayload.Load(), wireWriteRaw.Load())
	}
	go func() {
		ticker := time.NewTicker(500 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-done:
				write()
				_ = file.Sync()
				_ = file.Close()
				return
			case <-ticker.C:
				write()
			}
		}
	}()
	return func() { close(done) }, nil
}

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

// Pause stops new data-plane operations for the session. The caller also
// stops the session's normal output queue.
func (p *SessionDataPlane) Pause(sessionID uint64) error {
	if err := p.sessions.Pause(sessionID); err != nil {
		return err
	}
	return nil
}

func (p *SessionDataPlane) Resume(sessionID uint64) error {
	return p.sessions.Resume(sessionID)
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

func (p *SessionDataPlane) RoundTrip(sessionID uint64, opCode uint8, body []byte) (uint16, []byte) {
	status, responseBody, _ := p.RoundTripContext(context.Background(), sessionID, opCode, body, 0)
	return status, responseBody
}

func (p *SessionDataPlane) RoundTripContext(ctx context.Context, sessionID uint64, opCode uint8, body []byte, gbps float64) (uint16, []byte, error) {
	if err := ctx.Err(); err != nil {
		return proto.StatusSessionUnavailable, nil, err
	}
	switch opCode {
	case proto.OpSessionPause:
		if sessionID == 0 || len(body) != 0 {
			return proto.StatusBadHeader, nil, nil
		}
		if err := p.Pause(sessionID); err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		return proto.StatusOK, nil, nil
	case proto.OpSessionResume:
		if sessionID == 0 || len(body) != 0 {
			return proto.StatusBadHeader, nil, nil
		}
		if err := p.Resume(sessionID); err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		return proto.StatusOK, nil, nil
	case proto.OpCompactRenegotiate:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil, nil
		}
		versions, err := proto.ParseCompactVersions(body)
		if err != nil {
			return proto.StatusBadBody, nil, nil
		}
		selected, serverVersions, warning, err := p.Renegotiate(sessionID, versions)
		if err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		return proto.StatusOK, proto.BuildCompactRenegotiateResponseBody(selected, serverVersions, warning), nil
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
		wireReadRaw.Add(int64(length))
		data, err := p.sessions.ReadContext(ctx, sessionID, offset, length)
		if err != nil {
			if ctx.Err() != nil {
				return proto.StatusSessionUnavailable, nil, ctx.Err()
			}
			return MapSessionErrorStatus(err), nil, nil
		}
		responseBody, err := proto.BuildReadResponseBodyForVersion(data, compactVersion, p.dataPlaneConfig, gbps)
		if err != nil {
			log.Printf("data plane read encode failed: version=%d offset=%d length=%d err=%v", compactVersion, offset, length, err)
			return proto.StatusSessionUnavailable, nil, nil
		}
		wireReadPayload.Add(int64(len(responseBody)))
		return proto.StatusOK, responseBody, nil
	case proto.OpWriteAt:
		if sessionID == 0 {
			return proto.StatusBadHeader, nil, nil
		}
		compactVersion, err := p.sessions.CompactVersion(sessionID)
		if err != nil {
			return MapSessionErrorStatus(err), nil, nil
		}
		wireWritePayload.Add(int64(len(body)))
		offset, length, data, err := proto.ParseReadWriteBodyForVersion(body, compactVersion)
		if err != nil {
			log.Printf("data plane write decode failed: version=%d body=%d err=%v", compactVersion, len(body), err)
			return proto.StatusBadBody, nil, nil
		}
		wireWriteRaw.Add(int64(length))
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
	case session.ErrSessionPaused:
		return proto.StatusSessionPaused
	case session.ErrSessionActive:
		return proto.StatusSessionActive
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
