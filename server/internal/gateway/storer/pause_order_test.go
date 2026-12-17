package storer

import (
	"testing"

	"yumedisk/server/internal/proto"
)

func TestPauseAckChecksWireOrderPerSession(t *testing.T) {
	c := &connection{pending: make(map[uint64]pendingRPC)}
	for i, op := range []uint8{proto.OpReadAt, proto.OpSessionPause, proto.OpSessionPause} {
		id := uint64(7)
		if i == 2 {
			id = 8
		}
		h := proto.Header{OpCode: op, RequestID: uint64(i + 1), SessionID: id}
		c.pending[h.RequestID] = pendingRPC{h, make(chan []byte, 1)}
	}
	ack := func(req uint64) uint64 {
		h := c.pending[req].header
		h.Flags = proto.FlagResponse
		return c.handleResponse(h, proto.BuildSuccessResponse(h, nil))
	}
	if id := ack(3); id != 0 {
		t.Fatal("unrelated pending read blocked pause")
	}
	if id := ack(2); id != 7 {
		t.Fatal("accepted early pause acknowledgement")
	}
	if id := ack(1); id != 0 {
		t.Fatal("read completion failed")
	}
	if id := ack(2); id != 0 {
		t.Fatal("rejected drained session")
	}
}
