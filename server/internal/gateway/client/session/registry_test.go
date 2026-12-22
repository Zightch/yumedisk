package session

import "testing"

func TestConcurrentRemovalHasOneOwner(t *testing.T) {
	r := newRegistry()
	for i := range 128 {
		rec := Record{ClientConnectionID: 1, RouteConnectionID: 2, UpstreamSessionID: uint64(i + 1)}
		id := r.Open(rec)
		if id == 0 || r.Open(rec) != 0 {
			t.Fatal("duplicate upstream id overwrote mapping")
		}
		owners := make(chan int, 4)
		go func() { owners <- len(r.CloseConnection(1)) }()
		go func() { owners <- len(r.CloseRouteConnection(2)) }()
		count := func(_ Record, ok bool) {
			if ok {
				owners <- 1
			} else {
				owners <- 0
			}
		}
		go func() { count(r.Close(id)) }()
		go func() { count(r.CloseRouteSession(2, rec.UpstreamSessionID)) }()
		n := 0
		for range 4 {
			n += <-owners
		}
		if n != 1 || len(r.items)+len(r.byConn)+len(r.byUpstream) != 0 {
			t.Fatalf("iteration %d: owners=%d or stale index", i, n)
		}
	}
}
