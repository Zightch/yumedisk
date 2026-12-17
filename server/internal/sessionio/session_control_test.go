package sessionio

import (
	"context"
	"testing"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

type controlPeer struct {
	blocked   chan struct{}
	cancelled chan struct{}
}

func (*controlPeer) HandleFrame(f frameclass.Frame) ([]byte, error) {
	if f.Header.Flags == proto.FlagNotice {
		return nil, nil
	}
	return proto.BuildSuccessResponse(f.Header, nil), nil
}

func (p *controlPeer) HandleFrameContext(ctx context.Context, f frameclass.Frame) ([]byte, error) {
	if f.Header.SessionID == 7 && f.Header.OpCode == proto.OpSessionPause {
		close(p.blocked)
		<-ctx.Done()
		close(p.cancelled)
		return nil, ctx.Err()
	}
	return p.HandleFrame(f)
}

func TestStrictSessionControl(t *testing.T) {
	for _, profile := range []frameclass.ConnectionProfile{frameclass.ClientFacingProfile, frameclass.StorerLinkProfile} {
		conn := newScriptedConn(false)
		peer := &controlPeer{make(chan struct{}), make(chan struct{})}
		r := NewRuntimeWithProfile(conn, peer, profile, 0)
		for _, id := range []uint64{7, 8, 9, 10} {
			r.registerOpen(proto.BuildResponseWithSessionID(proto.Header{OpCode: proto.OpSessionOpen, RequestID: id}, proto.StatusOK, id, nil))
		}
		go r.Run()
		defer r.Close()
		send := func(op uint8, id uint64, body []byte) { conn.enqueueReadPayload(buildPayload(op, 0, id, body)) }
		expect := func(op uint8, id uint64, status uint16) {
			t.Helper()
			payload := conn.readWrittenPayload(t)
			h, err := proto.ParseHeader(payload)
			if err != nil || h.OpCode != op || h.SessionID != id || h.StatusCode != status {
				t.Fatalf("got %+v, want op=%d session=%d status=%d", h, op, id, status)
			}
			if op == proto.OpSessionCloseNotice {
				reason, err := proto.ParseSessionCloseNoticeBody(payload[proto.HeaderSize:])
				if err != nil || reason != proto.SessionCloseReasonProtocolError {
					t.Fatalf("invalid close reason %v", reason)
				}
			}
		}
		send(proto.OpReadAt, 8, proto.BuildReadBody(0, 1))
		expect(proto.OpReadAt, 8, proto.StatusSessionPaused)
		send(proto.OpSessionPause, 8, nil)
		expect(proto.OpSessionCloseNotice, 8, proto.StatusOK)
		for _, id := range []uint64{7, 9, 10} {
			send(proto.OpSessionResume, id, nil)
			expect(proto.OpSessionResume, id, proto.StatusOK)
		}
		send(proto.OpSessionPause, 7, nil)
		select {
		case <-peer.blocked:
		case <-time.After(time.Second):
			t.Fatal("pause did not start")
		}
		send(proto.OpSessionResume, 9, nil)
		expect(proto.OpSessionCloseNotice, 9, proto.StatusOK)
		send(proto.OpReadAt, 7, proto.BuildReadBody(0, 1))
		expect(proto.OpReadAt, 7, proto.StatusSessionPaused)
		send(proto.OpSessionPause, 10, nil)
		expect(proto.OpSessionPause, 10, proto.StatusOK)
		send(proto.OpSessionPause, 10, nil)
		expect(proto.OpSessionCloseNotice, 10, proto.StatusOK)
		conn.enqueueReadPayload(proto.BuildNotice(proto.OpSessionCloseNotice, 7, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)))
		select {
		case <-peer.cancelled:
		case <-time.After(time.Second):
			t.Fatal("close did not cancel pause")
		}
	}
}
