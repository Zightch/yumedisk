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

func (*controlPeer) respond(f frameclass.Frame) ([]byte, error) {
	if f.Header.Flags == proto.FlagNotice {
		return nil, nil
	}
	return proto.BuildSuccessResponse(f.Header, nil), nil
}

func (p *controlPeer) HandleFrame(ctx context.Context, f frameclass.Frame) ([]byte, error) {
	if f.Header.SessionID == 7 && f.Header.OpCode == proto.OpSessionPause {
		close(p.blocked)
		<-ctx.Done()
		close(p.cancelled)
		return nil, ctx.Err()
	}
	return p.respond(f)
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
		send(proto.OpCompactRenegotiate, 7, proto.BuildCompactVersionsBody([]uint16{0}))
		expect(proto.OpCompactRenegotiate, 7, proto.StatusSessionActive)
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

type describePeer struct {
	started, cancelled, closed chan struct{}
}

func (p *describePeer) HandleFrame(ctx context.Context, f frameclass.Frame) ([]byte, error) {
	switch f.Header.OpCode {
	case proto.OpSessionDescribe:
		if f.Header.SessionID == 7 {
			close(p.started)
			<-ctx.Done()
			close(p.cancelled)
			return nil, ctx.Err()
		}
	case proto.OpSessionCloseNotice:
		close(p.closed)
		return nil, nil
	case proto.OpSessionOpen:
		return proto.BuildResponseWithSessionID(f.Header, proto.StatusOK, 9, nil), nil
	}
	return proto.BuildSuccessResponse(f.Header, nil), nil
}

func TestBlockedDescribeDoesNotOwnLifecycle(t *testing.T) {
	for _, profile := range []frameclass.ConnectionProfile{frameclass.ClientFacingProfile, frameclass.StorerLinkProfile} {
		conn := newScriptedConn(false)
		peer := &describePeer{make(chan struct{}), make(chan struct{}), make(chan struct{})}
		r := NewRuntimeWithProfile(conn, peer, profile, 0)
		defer r.Close()
		activateSession(r, 7)
		activateSession(r, 8)
		go r.Run()
		wait := func(ch <-chan struct{}, msg string) {
			t.Helper()
			select {
			case <-ch:
			case <-time.After(time.Second):
				t.Fatal(msg)
			}
		}
		roundTrip := func(op uint8, id uint64, body []byte, want uint16) {
			t.Helper()
			conn.enqueueReadPayload(buildPayload(op, 0, id, body))
			h, err := proto.ParseHeader(conn.readWrittenPayload(t))
			if err != nil || h.OpCode != op || h.StatusCode != want {
				t.Fatalf("response: %+v, %v", h, err)
			}
		}
		conn.enqueueReadPayload(buildPayload(proto.OpSessionDescribe, 0, 7, nil))
		wait(peer.started, "Describe not started")
		roundTrip(proto.OpSessionDescribe, 8, nil, proto.StatusOK)
		var body []byte
		if profile == frameclass.ClientFacingProfile {
			body = proto.BuildSessionOpenRequestBody(1)
		}
		roundTrip(proto.OpSessionOpen, 0, body, proto.StatusOK)
		conn.enqueueReadPayload(proto.BuildNotice(proto.OpSessionCloseNotice, 7, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)))
		wait(peer.cancelled, "Close did not interrupt Describe")
		wait(peer.closed, "Close did not reach backend")
		roundTrip(proto.OpSessionDescribe, 7, nil, proto.StatusSessionUnavailable)
		roundTrip(proto.OpSessionDescribe, 8, nil, proto.StatusOK)
	}
}

func TestResumeAdmissionWaitsForWriterSelection(t *testing.T) {
	conn := newScriptedConn(true)
	r := NewRuntimeWithProfile(conn, &controlPeer{}, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	if err := r.writer.WritePayload([]byte("blocked")); err != nil {
		t.Fatal(err)
	}
	conn.waitFirstFrameStarted(t)
	// Enter after the read loop's transition. Running the handler inline
	// gives a deterministic boundary: queued ResumeAck, writer still busy.
	s := activateSession(r, 7)
	s.phase = resuming
	f := frameclass.Frame{Header: proto.Header{OpCode: proto.OpSessionResume, RequestID: 1, SessionID: 7}}
	r.runControl(f, s)
	read := frameclass.Frame{Header: proto.Header{OpCode: proto.OpReadAt, SessionID: 7}}
	if _, status := r.admit(&read); status != proto.StatusSessionPaused {
		t.Fatalf("early read: %d", status)
	}
	conn.releaseFirstFrame()
	_ = conn.readWrittenPayload(t)
	h, err := proto.ParseHeader(conn.readWrittenPayload(t))
	if err != nil || h.OpCode != proto.OpSessionResume || h.StatusCode != proto.StatusOK {
		t.Fatalf("ResumeAck: %+v %v", h, err)
	}
	if _, status := r.admit(&read); status != proto.StatusOK {
		t.Fatalf("read after ResumeAck: %d", status)
	}
	read.Enqueued()
	r.complete(&s.replies)
}

type openClosePeer struct {
	firstOpen, closeStarted, finishClose, finishOpen chan struct{}
	events                                           chan uint8
}

func (p *openClosePeer) HandleFrame(ctx context.Context, f frameclass.Frame) ([]byte, error) {
	switch f.Header.OpCode {
	case proto.OpSessionOpen:
		authID, err := proto.ParseSessionOpenRequestBody(f.Body)
		if err != nil {
			return nil, err
		}
		if authID == 1 {
			close(p.firstOpen)
			select {
			case <-p.finishOpen:
			case <-ctx.Done():
				return nil, ctx.Err()
			}
		} else {
			p.events <- proto.OpSessionOpen
		}
		return proto.BuildResponseWithSessionID(f.Header, proto.StatusOK, authID+10, nil), nil
	case proto.OpSessionCloseNotice:
		close(p.closeStarted)
		select {
		case <-p.finishClose:
		case <-ctx.Done():
			return nil, ctx.Err()
		}
		p.events <- proto.OpSessionCloseNotice
		return nil, nil
	}
	return proto.BuildSuccessResponse(f.Header, nil), nil
}

func TestCloseBypassesBlockedOpenButPrecedesReopen(t *testing.T) {
	conn := newScriptedConn(false)
	peer := &openClosePeer{
		firstOpen: make(chan struct{}), closeStarted: make(chan struct{}),
		finishClose: make(chan struct{}), finishOpen: make(chan struct{}), events: make(chan uint8, 2),
	}
	r := NewRuntimeWithProfile(conn, peer, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	activateSession(r, 7)
	go r.Run()
	open := func(id uint64) {
		conn.enqueueReadPayload(buildPayload(proto.OpSessionOpen, 0, 0, proto.BuildSessionOpenRequestBody(id)))
	}
	open(1)
	select {
	case <-peer.firstOpen:
	case <-time.After(time.Second):
		t.Fatal("Open did not start")
	}
	conn.enqueueReadPayload(proto.BuildNotice(proto.OpSessionCloseNotice, 7, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)))
	select {
	case <-peer.closeStarted:
	case <-time.After(time.Second):
		t.Fatal("Close queued behind blocked Open")
	}
	open(2)
	close(peer.finishOpen)
	if h, err := proto.ParseHeader(conn.readWrittenPayload(t)); err != nil || h.SessionID != 11 {
		t.Fatalf("first Open: %+v %v", h, err)
	}
	conn.enqueueReadPayload(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	if h, err := proto.ParseHeader(conn.readWrittenPayload(t)); err != nil || h.OpCode != proto.OpConnHeartbeat {
		t.Fatalf("heartbeat: %+v %v", h, err)
	}
	close(peer.finishClose)
	for _, want := range []uint8{proto.OpSessionCloseNotice, proto.OpSessionOpen} {
		select {
		case event := <-peer.events:
			if event != want {
				t.Fatalf("got %d before %d", event, want)
			}
		case <-time.After(time.Second):
			t.Fatal("stalled after close")
		}
	}
	if h, err := proto.ParseHeader(conn.readWrittenPayload(t)); err != nil || h.SessionID != 12 {
		t.Fatalf("second Open: %+v %v", h, err)
	}
}
