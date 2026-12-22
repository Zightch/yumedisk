package session

import (
	"sync"
)

type managedRecord struct {
	record   Record
	inFlight uint32
}

type Manager struct {
	nextID    uint64
	exclusive bool
	mu        sync.RWMutex
	items     map[uint64]managedRecord
}

type IOLease struct {
	releaseFn func()
	once      sync.Once
}

func NewExclusiveManager() *Manager {
	return &Manager{exclusive: true, items: make(map[uint64]managedRecord)}
}
func NewSharedManager() *Manager { return &Manager{items: make(map[uint64]managedRecord)} }

func (s *Manager) Open(record Record) (Record, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	// Closing writers retain their slot through the last I/O lease.
	if s.exclusive && len(s.items) != 0 {
		return Record{}, ErrSessionOpenRejected
	}
	s.nextID++
	if s.nextID == 0 {
		s.nextID++
	}
	record.ID = s.nextID
	record.Closing = false
	s.items[record.ID] = managedRecord{record: record}
	return record, nil
}

func (s *Manager) Get(id uint64) (Record, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	entry, ok := s.items[id]
	return entry.record, ok
}

func (s *Manager) SetCompactVersion(id uint64, version uint16) bool {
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

func (s *Manager) SetPaused(id uint64, paused bool) bool {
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

func (s *Manager) List() []Record {
	s.mu.RLock()
	defer s.mu.RUnlock()
	records := make([]Record, 0, len(s.items))
	for _, entry := range s.items {
		records = append(records, entry.record)
	}
	return records
}

func (s *Manager) Close(id uint64) {
	s.mu.Lock()
	s.closeLocked(id)
	s.mu.Unlock()
}

func (s *Manager) CloseConnection(connectionID uint64) {
	s.mu.Lock()
	for id, entry := range s.items {
		if entry.record.Connection == connectionID {
			s.closeLocked(id)
		}
	}
	s.mu.Unlock()
}

func (s *Manager) BeginIO(sessionID uint64, admittedBeforePause bool) (Record, *IOLease, error) {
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

func (s *Manager) endIO(sessionID uint64) {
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

func (s *Manager) closeLocked(sessionID uint64) {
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
