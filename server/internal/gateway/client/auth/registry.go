package clientauth

import (
	"sync"
	"time"
	"yumedisk/server/internal/route"

	"yumedisk/server/internal/proto"
)

type Grant struct {
	ID               uint64
	ClientConnection uint64
	RouteConnection  uint64
	DiskID           string
	ExpiresAt        time.Time
}

type Registry struct {
	nextID uint64
	now    func() time.Time

	mu      sync.Mutex
	items   map[uint64]Grant
	byConn  map[uint64]map[uint64]struct{}
	byRoute map[uint64]map[uint64]struct{}
}

func NewRegistry() *Registry {
	return &Registry{
		now:     time.Now,
		items:   make(map[uint64]Grant),
		byConn:  make(map[uint64]map[uint64]struct{}),
		byRoute: make(map[uint64]map[uint64]struct{}),
	}
}

func (r *Registry) Issue(connectionID uint64, entry route.Entry, expiresAt time.Time) uint64 {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.nextID++
	if r.nextID == 0 {
		r.nextID++
	}
	id := r.nextID
	item := Grant{ID: id, ClientConnection: connectionID, RouteConnection: entry.ConnectionID, DiskID: entry.DiskID, ExpiresAt: expiresAt}
	// Retire unused grants on the next successful authentication. No timer
	// or process-wide scan is needed for long-lived connections.
	now := r.now()
	for prev := range r.byConn[connectionID] {
		if !r.items[prev].ExpiresAt.After(now) {
			r.removeLocked(prev)
		}
	}
	r.items[id] = item
	if _, ok := r.byConn[connectionID]; !ok {
		r.byConn[connectionID] = make(map[uint64]struct{})
	}
	r.byConn[connectionID][id] = struct{}{}
	if _, ok := r.byRoute[entry.ConnectionID]; !ok {
		r.byRoute[entry.ConnectionID] = make(map[uint64]struct{})
	}
	r.byRoute[entry.ConnectionID][id] = struct{}{}
	return id
}

func (r *Registry) Lookup(id uint64, connectionID uint64) (Grant, uint16, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()

	item, ok := r.items[id]
	if !ok || item.ClientConnection != connectionID {
		return Grant{}, proto.StatusAuthIDInvalid, false
	}
	if !item.ExpiresAt.After(r.now()) {
		r.removeLocked(id)
		return Grant{}, proto.StatusAuthIDExpired, false
	}
	return item, proto.StatusOK, true
}

func (r *Registry) Consume(id uint64) (Grant, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()

	item, ok := r.items[id]
	if !ok {
		return Grant{}, false
	}
	r.removeLocked(id)
	return item, true
}

func (r *Registry) CloseConnection(connectionID uint64) {
	r.mu.Lock()
	for id := range r.byConn[connectionID] {
		r.removeLocked(id)
	}
	r.mu.Unlock()
}

func (r *Registry) CloseRoute(routeID uint64) {
	r.mu.Lock()
	for id := range r.byRoute[routeID] {
		r.removeLocked(id)
	}
	r.mu.Unlock()
}

func (r *Registry) removeLocked(id uint64) {
	item, ok := r.items[id]
	if !ok {
		return
	}
	delete(r.items, id)
	removeGrantIndex(r.byConn, item.ClientConnection, id)
	removeGrantIndex(r.byRoute, item.RouteConnection, id)
}

func removeGrantIndex(index map[uint64]map[uint64]struct{}, owner, id uint64) {
	ids := index[owner]
	delete(ids, id)
	if len(ids) == 0 {
		delete(index, owner)
	}
}
