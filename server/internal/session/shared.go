package session

type sharedManager struct {
	state managerState
}

func NewSharedManager() Manager {
	return &sharedManager{
		state: newManagerState(),
	}
}

func (m *sharedManager) Open(record Record) (Record, error) {
	m.state.mu.Lock()
	defer m.state.mu.Unlock()
	return m.state.storeLocked(record), nil
}

func (m *sharedManager) Get(id uint64) (Record, bool) {
	return m.state.Get(id)
}

func (m *sharedManager) SetCompactVersion(id uint64, version uint16) bool {
	return m.state.SetCompactVersion(id, version)
}

func (m *sharedManager) SetPaused(id uint64, paused bool) bool {
	return m.state.SetPaused(id, paused)
}

func (m *sharedManager) List() []Record {
	return m.state.List()
}

func (m *sharedManager) Close(id uint64) {
	m.state.Close(id)
}

func (m *sharedManager) CloseConnection(connectionID uint64) {
	m.state.CloseConnection(connectionID)
}

func (m *sharedManager) BeginIO(sessionID uint64, admittedBeforePause bool) (Record, *IOLease, error) {
	return m.state.BeginIO(sessionID, admittedBeforePause)
}
