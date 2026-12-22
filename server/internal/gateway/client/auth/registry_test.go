package clientauth

import (
	"testing"
	"time"

	"yumedisk/server/internal/route"
)

func TestGrantRetirementIsScopedToRouteConnection(t *testing.T) {
	r := NewRegistry()
	now := time.Unix(100, 0)
	r.now = func() time.Time { return now }
	grant := func(link uint64) uint64 {
		return r.Issue(1, route.Entry{DiskID: "same-disk", ConnectionID: link}, now.Add(time.Minute))
	}
	old, current := grant(7), grant(8)
	r.CloseRoute(7)
	if _, _, ok := r.Lookup(old, 1); ok {
		t.Fatal("old grant still valid")
	}
	if g, _, ok := r.Lookup(current, 1); !ok || g.RouteConnection != 8 {
		t.Fatal("replacement grant lost")
	}
	now = now.Add(time.Minute)
	next := grant(9)
	if len(r.items) != 1 || len(r.byRoute) != 1 || len(r.byConn[1]) != 1 {
		t.Fatal("expired grant remained indexed")
	}
	if _, ok := r.Consume(next); !ok || len(r.items)+len(r.byRoute)+len(r.byConn) != 0 {
		t.Fatal("grant removal left stale index")
	}
}
