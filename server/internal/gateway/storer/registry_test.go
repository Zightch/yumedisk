package storer

import (
	"net"
	"testing"

	"yumedisk/server/internal/route"
)

func TestRoutePublicationAndReplacement(t *testing.T) {
	r := NewRegistry()
	for _, id := range []uint64{7, 8} {
		local, peer := net.Pipe()
		defer peer.Close()
		c := r.AttachConnectionWithWriteTimeout(id, local, 0)
		defer r.DisconnectConnection(id)
		entry := route.Entry{DiskID: "disk", RouteTarget: "remote", ConnectionID: id}
		if err := r.routes.Register(entry); err != nil {
			t.Fatal(err)
		}
		if _, ok := r.LookupRoute("disk"); ok {
			t.Fatal("route published before RegisterAck")
		}
		c.registered.Store(true)
		if id == 8 {
			r.DisconnectConnection(7)
		}
		if got, ok := r.LookupRoute("disk"); !ok || got != entry {
			t.Fatal("route missing after RegisterAck")
		}
		r.DisconnectConnection(id)
		if _, ok := r.LookupRoute("disk"); ok {
			t.Fatal("route survived disconnect")
		}
	}
}
