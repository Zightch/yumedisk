package storersession

import (
	"context"
	"errors"
	"fmt"

	"yumedisk/server/internal/proto"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
)

const compactVersionRaw uint16 = 0

type Service struct {
	manager  *serversession.Manager
	storage  *storage.Backend
	metadata serversession.Metadata

	writeCommittedHook func(serversession.Record)
}

func NewService(manager *serversession.Manager, storage *storage.Backend, metadata serversession.Metadata) *Service {
	return &Service{
		manager:  manager,
		storage:  storage,
		metadata: metadata,
	}
}

func (s *Service) Open(connectionID uint64) (serversession.Record, error) {
	record, err := s.manager.Open(serversession.Record{
		Connection:     connectionID,
		Paused:         true,
		CompactVersion: compactVersionRaw,
		Metadata:       s.metadata,
	})
	if err != nil {
		return serversession.Record{}, err
	}
	return record, nil
}

func (s *Service) Close(sessionID uint64) {
	s.manager.Close(sessionID)
}

func (s *Service) SetCompactVersion(sessionID uint64, version uint16) bool {
	return s.manager.SetCompactVersion(sessionID, version)
}

func (s *Service) Pause(sessionID uint64) error {
	if !s.manager.SetPaused(sessionID, true) {
		return serversession.ErrSessionUnavailable
	}
	return nil
}

func (s *Service) Resume(sessionID uint64) error {
	if !s.manager.SetPaused(sessionID, false) {
		return serversession.ErrSessionUnavailable
	}
	return nil
}

func (s *Service) Paused(sessionID uint64) (bool, error) {
	record, ok := s.manager.Get(sessionID)
	if !ok || record.Closing {
		return false, serversession.ErrSessionUnavailable
	}
	return record.Paused, nil
}

func (s *Service) CompactVersion(sessionID uint64) (uint16, error) {
	record, ok := s.manager.Get(sessionID)
	if !ok || record.Closing {
		return 0, serversession.ErrSessionUnavailable
	}
	return record.CompactVersion, nil
}

func (s *Service) CloseConnection(connectionID uint64) {
	s.manager.CloseConnection(connectionID)
}

func (s *Service) Describe(sessionID uint64) (serversession.Metadata, error) {
	record, ok := s.manager.Get(sessionID)
	if !ok || record.Closing {
		return serversession.Metadata{}, serversession.ErrSessionUnavailable
	}
	return record.Metadata, nil
}

func (s *Service) Metadata() serversession.Metadata {
	return s.metadata
}

func (s *Service) LiveSessionIDs() []uint64 {
	records := s.manager.List()
	sessionIDs := make([]uint64, 0, len(records))
	for _, record := range records {
		if record.Closing {
			continue
		}
		sessionIDs = append(sessionIDs, record.ID)
	}
	return sessionIDs
}

func (s *Service) SetWriteCommittedHook(hook func(serversession.Record)) {
	s.writeCommittedHook = hook
}

func (s *Service) Manager() *serversession.Manager {
	return s.manager
}

// IO pins the session and its negotiated version for one operation.
// Release also lets a closing exclusive session yield its writer slot.
type IO struct {
	service *Service
	record  serversession.Record
	lease   *serversession.IOLease
}

func (s *Service) BeginIO(id uint64, admittedBeforePause bool) (IO, error) {
	record, lease, err := s.manager.BeginIO(id, admittedBeforePause)
	if err != nil {
		return IO{}, err
	}
	return IO{s, record, lease}, nil
}

func (op *IO) Release()        { op.lease.Release() }
func (op *IO) Version() uint16 { return op.record.CompactVersion }

func (op *IO) Read(ctx context.Context, offset uint64, length uint32) ([]byte, error) {
	record := op.record
	if length == 0 {
		return nil, serversession.ErrBadBody
	}
	if length > proto.MaxDataPlaneRawBytes {
		return nil, serversession.ErrIOLimit
	}
	if offset > record.Metadata.DiskSizeBytes || uint64(length) > record.Metadata.DiskSizeBytes-offset {
		return nil, serversession.ErrOutOfRange
	}

	data := make([]byte, length)
	if err := op.service.storage.ReadAtContext(ctx, offset, data); err != nil {
		if ctxErr := ctx.Err(); ctxErr != nil {
			return nil, ctxErr
		}
		return nil, mapStorageError(err)
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	return data, nil
}

func (op *IO) Write(ctx context.Context, offset uint64, data []byte) error {
	record := op.record
	if record.Metadata.ReadOnly {
		return serversession.ErrReadOnly
	}
	if len(data) == 0 || len(data) > int(proto.MaxDataPlaneRawBytes) {
		return serversession.ErrIOLimit
	}
	if offset > record.Metadata.DiskSizeBytes || uint64(len(data)) > record.Metadata.DiskSizeBytes-offset {
		return serversession.ErrOutOfRange
	}

	if err := op.service.storage.WriteAtContext(ctx, offset, data); err != nil {
		if ctxErr := ctx.Err(); ctxErr != nil {
			return ctxErr
		}
		return mapStorageError(err)
	}
	if hook := op.service.writeCommittedHook; hook != nil {
		hook(record)
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	return nil
}

func mapStorageError(err error) error {
	switch {
	case errors.Is(err, context.Canceled), errors.Is(err, context.DeadlineExceeded):
		return err
	case errors.Is(err, storage.ErrReadOnly):
		return serversession.ErrReadOnly
	case errors.Is(err, storage.ErrOutOfRange):
		return serversession.ErrOutOfRange
	case errors.Is(err, storage.ErrIOFailed):
		return serversession.ErrIOFailed
	default:
		return fmt.Errorf("storage error: %w", err)
	}
}
