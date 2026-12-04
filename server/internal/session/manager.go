package session

import (
	"sync"
	"sync/atomic"
)

type Manager interface {
	Open(record Record) (Record, error)
	Get(id uint64) (Record, bool)
	List() []Record
	Close(id uint64)
	CloseConnection(connectionID uint64)
	SetCompactVersion(id uint64, version uint16) bool
	SetPaused(id uint64, paused bool) bool
	BeginIO(sessionID uint64, admittedBeforePause bool) (Record, *IOLease, error)
}

type managedRecord struct {
	record   Record
	inFlight uint32
}

type managerState struct {
	nextID atomic.Uint64
	mu     sync.RWMutex
	items  map[uint64]managedRecord
}

type IOLease struct {
	releaseFn func()
	once      sync.Once
}

func newManagerState() managerState {
	return managerState{
		items: make(map[uint64]managedRecord),
	}
}

func (s *managerState) nextSessionIDLocked() uint64 {
	recordID := s.nextID.Add(1)
	if recordID == 0 {
		recordID = s.nextID.Add(1)
	}
	return recordID
}

func (s *managerState) storeLocked(record Record) Record {
	record.ID = s.nextSessionIDLocked()
	record.Closing = false
	s.items[record.ID] = managedRecord{record: record}
	return record
}

func (s *managerState) Get(id uint64) (Record, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	entry, ok := s.items[id]
	return entry.record, ok
}

func (s *managerState) SetCompactVersion(id uint64, version uint16) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	entry, ok := s.items[id]
	if !ok || entry.record.Closing {
		return false
	}
	entry.record.CompactVersion = version
	s.items[id] = entry
	return true
}

func (s *managerState) SetPaused(id uint64, paused bool) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	entry, ok := s.items[id]
	if !ok || entry.record.Closing {
		return false
	}
	entry.record.Paused = paused
	s.items[id] = entry
	return true
}

func (s *managerState) List() []Record {
	s.mu.RLock()
	defer s.mu.RUnlock()
	records := make([]Record, 0, len(s.items))
	for _, entry := range s.items {
		records = append(records, entry.record)
	}
	return records
}

func (s *managerState) Close(id uint64) {
	s.mu.Lock()
	s.closeLocked(id)
	s.mu.Unlock()
}

func (s *managerState) CloseConnection(connectionID uint64) {
	s.mu.Lock()
	for id, entry := range s.items {
		if entry.record.Connection == connectionID {
			s.closeLocked(id)
		}
	}
	s.mu.Unlock()
}

func (s *managerState) BeginIO(sessionID uint64, admittedBeforePause bool) (Record, *IOLease, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	entry, ok := s.items[sessionID]
	if !ok || entry.record.Closing {
		return Record{}, nil, ErrSessionUnavailable
	}
	/* 暂停前已经准入的请求继续执行；只有暂停之后才到达的请求被 0x1204
	   拒绝。暂停标记在读循环里按帧的读入顺序产生，所以这个例外不会放行
	   暂停后发来的请求。 */
	if entry.record.Paused && !admittedBeforePause {
		return Record{}, nil, ErrSessionPaused
	}
	entry.inFlight++
	s.items[sessionID] = entry
	return entry.record, &IOLease{
		releaseFn: func() {
			s.endIO(sessionID)
		},
	}, nil
}

func (s *managerState) endIO(sessionID uint64) {
	s.mu.Lock()
	entry, ok := s.items[sessionID]
	if !ok {
		s.mu.Unlock()
		return
	}
	if entry.inFlight > 0 {
		entry.inFlight--
	}
	if entry.record.Closing && entry.inFlight == 0 {
		delete(s.items, sessionID)
		s.mu.Unlock()
		return
	}
	s.items[sessionID] = entry
	s.mu.Unlock()
}

func (s *managerState) closeLocked(sessionID uint64) {
	entry, ok := s.items[sessionID]
	if !ok {
		return
	}
	entry.record.Closing = true
	if entry.inFlight == 0 {
		delete(s.items, sessionID)
		return
	}
	s.items[sessionID] = entry
}

func (l *IOLease) Release() {
	if l == nil || l.releaseFn == nil {
		return
	}
	l.once.Do(l.releaseFn)
}
