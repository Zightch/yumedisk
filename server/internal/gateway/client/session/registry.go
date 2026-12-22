package session

import "sync"

const gatewaySessionBaseID = uint64(1) << 63

type Record struct {
	ID                 uint64
	ClientConnectionID uint64
	RouteConnectionID  uint64
	UpstreamSessionID  uint64
}

type registry struct {
	nextID uint64

	mu         sync.RWMutex
	items      map[uint64]Record
	byConn     map[uint64]map[uint64]struct{}
	byUpstream map[uint64]map[uint64]uint64
}

func newRegistry() *registry {
	return &registry{
		items:      make(map[uint64]Record),
		byConn:     make(map[uint64]map[uint64]struct{}),
		byUpstream: make(map[uint64]map[uint64]uint64),
	}
}

// Mapping publication and removal are serialized. A duplicate upstream ID
// must never overwrite the reverse index of an existing session.
func (r *registry) Open(record Record) uint64 {
	r.mu.Lock()
	defer r.mu.Unlock()
	upstream := r.byUpstream[record.RouteConnectionID]
	if record.UpstreamSessionID == 0 || upstream[record.UpstreamSessionID] != 0 {
		return 0
	}
	r.nextID++
	id := gatewaySessionBaseID + r.nextID
	if id == 0 {
		r.nextID++
		id++
	}
	record.ID = id
	if upstream == nil {
		upstream = make(map[uint64]uint64)
		r.byUpstream[record.RouteConnectionID] = upstream
	}
	upstream[record.UpstreamSessionID] = id
	if r.byConn[record.ClientConnectionID] == nil {
		r.byConn[record.ClientConnectionID] = make(map[uint64]struct{})
	}
	r.byConn[record.ClientConnectionID][id] = struct{}{}
	r.items[id] = record
	return id
}

func (r *registry) Lookup(id uint64) (Record, bool) {
	r.mu.RLock()
	record, ok := r.items[id]
	r.mu.RUnlock()
	return record, ok
}

func (r *registry) LookupOwned(id uint64, clientConnectionID uint64) (Record, bool) {
	record, ok := r.Lookup(id)
	if !ok || record.ClientConnectionID != clientConnectionID {
		return Record{}, false
	}
	return record, true
}

func (r *registry) LookupRouteSession(routeID, upstreamID uint64) (Record, bool) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	record, ok := r.items[r.byUpstream[routeID][upstreamID]]
	return record, ok
}

func (r *registry) removeLocked(id uint64) (Record, bool) {
	rec, ok := r.items[id]
	if !ok {
		return Record{}, false
	}
	delete(r.items, id)
	client := r.byConn[rec.ClientConnectionID]
	delete(client, id)
	if len(client) == 0 {
		delete(r.byConn, rec.ClientConnectionID)
	}
	upstream := r.byUpstream[rec.RouteConnectionID]
	delete(upstream, rec.UpstreamSessionID)
	if len(upstream) == 0 {
		delete(r.byUpstream, rec.RouteConnectionID)
	}
	return rec, true
}

func (r *registry) CloseRouteSession(routeID, upstreamID uint64) (Record, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.removeLocked(r.byUpstream[routeID][upstreamID])
}

func (r *registry) CloseOwned(id, connectionID uint64) (Record, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if _, ok := r.byConn[connectionID][id]; !ok {
		return Record{}, false
	}
	return r.removeLocked(id)
}

func (r *registry) Close(id uint64) (Record, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.removeLocked(id)
}

func (r *registry) CloseConnection(id uint64) []Record {
	r.mu.Lock()
	defer r.mu.Unlock()
	records := make([]Record, 0, len(r.byConn[id]))
	for key := range r.byConn[id] {
		rec, _ := r.removeLocked(key)
		records = append(records, rec)
	}
	return records
}

func (r *registry) CloseRouteConnection(id uint64) []Record {
	r.mu.Lock()
	defer r.mu.Unlock()
	records := make([]Record, 0, len(r.byUpstream[id]))
	for _, key := range r.byUpstream[id] {
		rec, _ := r.removeLocked(key)
		records = append(records, rec)
	}
	return records
}
