package connection

import (
	"errors"
	"sync"
)

type HeartbeatMarker interface {
	Mark()
}

type phase uint8

const (
	idle phase = iota
	authenticating
	opening
	closed
)

type State struct {
	ID uint64

	mu              sync.RWMutex
	phase           phase
	heartbeatMarker HeartbeatMarker
}

func (s *State) ConnectionID() uint64 {
	return s.ID
}

func (s *State) transition(from, to phase) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.phase != from {
		return errPhaseViolation
	}
	s.phase = to
	return nil
}

func (s *State) BeginAuth() error  { return s.transition(idle, authenticating) }
func (s *State) FinishAuth() error { return s.transition(authenticating, idle) }
func (s *State) FailAuth()         { _ = s.FinishAuth() }
func (s *State) PendingAuth() bool {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.phase == authenticating
}

func (s *State) BeginSessionOpen() error  { return s.transition(idle, opening) }
func (s *State) FinishSessionOpen() error { return s.transition(opening, idle) }
func (s *State) FailSessionOpen()         { _ = s.FinishSessionOpen() }

func (s *State) Close() {
	s.mu.Lock()
	s.phase = closed
	s.heartbeatMarker = nil
	s.mu.Unlock()
}

func (s *State) SetHeartbeatMarker(marker HeartbeatMarker) {
	s.mu.Lock()
	s.heartbeatMarker = marker
	s.mu.Unlock()
}

func (s *State) MarkHeartbeat() {
	s.mu.RLock()
	marker := s.heartbeatMarker
	s.mu.RUnlock()
	if marker != nil {
		marker.Mark()
	}
}

var errPhaseViolation = errors.New("connection phase violation")
