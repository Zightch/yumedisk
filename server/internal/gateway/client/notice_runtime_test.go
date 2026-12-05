package client

import (
	"bytes"
	"errors"
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/route"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/sessionio"
	"yumedisk/server/internal/sessionio/frameclass"
)

func TestNoticeRuntimeDoesNotStarveHeartbeat(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	writeStarted := make(chan struct{})
	server := &noticeTestConn{Conn: serverConn, writeStarted: writeStarted}
	handler := &noticeTestHandler{
		dataStarted:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := sessionio.NewRuntimeWithProfile(server, handler, frameclass.ClientFacingProfile, 0)
	notices := NewNoticeRuntime("whole client")
	notices.BindRuntime(41, runtime)

	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
		<-done
	}()

	if err := frame.WriteFrame(clientConn, noticeTestPayload(proto.OpReadAt, 1, 7)); err != nil {
		t.Fatalf("write data request: %v", err)
	}
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}
	select {
	case <-writeStarted:
	case <-time.After(time.Second):
		t.Fatal("data response did not start physical write")
	}

	noticeDone := make(chan struct{})
	go func() {
		notices.NotifySessionDataChanged(7, 41)
		close(noticeDone)
	}()
	select {
	case <-noticeDone:
	case <-time.After(200 * time.Millisecond):
		t.Fatal("data-changed notice waited for physical writer")
	}

	if err := frame.WriteFrame(clientConn, noticeTestPayload(proto.OpConnHeartbeat, 2, 0)); err != nil {
		t.Fatalf("write heartbeat request: %v", err)
	}
	select {
	case <-handler.heartbeatSeen:
	case <-time.After(time.Second):
		t.Fatal("heartbeat handler was starved by notice forwarding")
	}

	buffer := make([]byte, frame.MaxPayloadSize)
	dataResponse, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read data response: %v", err)
	}
	dataHeader, err := proto.ParseHeader(dataResponse)
	if err != nil || dataHeader.OpCode != proto.OpReadAt {
		t.Fatalf("unexpected data response: header=%+v err=%v", dataHeader, err)
	}
	heartbeatResponse, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read heartbeat response: %v", err)
	}
	heartbeatHeader, err := proto.ParseHeader(heartbeatResponse)
	if err != nil || heartbeatHeader.OpCode != proto.OpConnHeartbeat || heartbeatHeader.Flags != proto.FlagResponse {
		t.Fatalf("unexpected heartbeat response: header=%+v err=%v", heartbeatHeader, err)
	}
	notice, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read data-changed notice: %v", err)
	}
	noticeHeader, err := proto.ParseHeader(notice)
	if err != nil || noticeHeader.OpCode != proto.OpSessionDataChangedNotice || noticeHeader.Flags != proto.FlagNotice {
		t.Fatalf("unexpected data-changed notice: header=%+v err=%v", noticeHeader, err)
	}
}

func TestNoticeRuntimeDoesNotSendDataChangedAfterClose(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	runtime := sessionio.NewRuntimeWithProfile(serverConn, &noticeTestHandler{}, frameclass.ClientFacingProfile, 0)
	notices := NewNoticeRuntime("whole client")
	notices.BindRuntime(41, runtime)
	defer func() {
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
	}()

	notices.NotifySessionDataChanged(7, 41)
	notices.NotifySessionClosed(
		7,
		41,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonGatewayShutdown),
	)
	notices.NotifySessionDataChanged(7, 41)

	buffer := make([]byte, frame.MaxPayloadSize)
	/* A data-changed notice already selected by the writer before close is
	   enqueued may legitimately land first; the requirement is that no
	   data-changed notice follows the close notice. */
	seenClose := false
	deadline := time.Now().Add(2 * time.Second)
	for !seenClose {
		_ = clientConn.SetReadDeadline(deadline)
		next, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read close notice: %v", err)
		}
		header, err := proto.ParseHeader(next)
		if err != nil {
			t.Fatalf("parse notice: %v", err)
		}
		switch header.OpCode {
		case proto.OpSessionCloseNotice:
			if header.Flags != proto.FlagNotice {
				t.Fatalf("unexpected close notice flags: %+v", header)
			}
			seenClose = true
		case proto.OpSessionDataChangedNotice:
			/* Allowed only before the close notice. */
		default:
			t.Fatalf("unexpected first notice: header=%+v", header)
		}
	}
	_ = clientConn.SetReadDeadline(time.Time{})

	_ = clientConn.SetReadDeadline(time.Now().Add(50 * time.Millisecond))
	if _, err := frame.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("stale data-changed notice was sent after close")
	}
}

func TestNoticeRuntimeIsTheOnlyConnectionIndex(t *testing.T) {
	t.Parallel()

	notices := NewNoticeRuntime("gateway client")
	handler, err := NewHandler(noticeTestRoutes{}, noticeTestSessions{}, notices)
	if err != nil {
		t.Fatalf("new handler: %v", err)
	}

	runtime := &sessionio.Runtime{}
	handler.BindRuntime(7, runtime)
	if got := notices.RuntimeFor(7); got != runtime {
		t.Fatalf("notice runtime index = %p, want %p", got, runtime)
	}
	if got := handler.runtimeFor(7); got != runtime {
		t.Fatalf("handler runtime index = %p, want %p", got, runtime)
	}

	handler.UnbindRuntime(7)
	if got := notices.RuntimeFor(7); got != nil {
		t.Fatalf("runtime still indexed after unbind: %p", got)
	}
	if got := handler.runtimeFor(7); got != nil {
		t.Fatalf("handler still sees runtime after unbind: %p", got)
	}
}

type noticeTestHandler struct {
	dataStarted   chan struct{}
	heartbeatSeen chan struct{}
	dataOnce      sync.Once
	heartbeatOnce sync.Once
}

func (h *noticeTestHandler) HandleFrame(in frameclass.Frame) ([]byte, error) {
	header := in.Header
	switch header.OpCode {
	case proto.OpReadAt:
		h.dataOnce.Do(func() { close(h.dataStarted) })
		return proto.BuildResponseWithSessionID(header, proto.StatusOK, header.SessionID, bytes.Repeat([]byte{0xA5}, frame.MaxPayloadSize-proto.HeaderSize)), nil
	case proto.OpConnHeartbeat:
		h.heartbeatOnce.Do(func() { close(h.heartbeatSeen) })
		return proto.BuildSuccessResponse(header, nil), nil
	default:
		return nil, errors.New("unexpected notice test opcode")
	}
}

func noticeTestPayload(opCode uint8, requestID uint64, sessionID uint64) []byte {
	var body []byte
	if opCode == proto.OpReadAt {
		body = proto.BuildReadBody(0, 4096)
	}
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	return payload
}

type noticeTestConn struct {
	net.Conn
	writeStarted chan struct{}
	writeOnce    sync.Once
}

func (c *noticeTestConn) Write(payload []byte) (int, error) {
	c.writeOnce.Do(func() { close(c.writeStarted) })
	return c.Conn.Write(payload)
}

type noticeTestRoutes struct{}

func (noticeTestRoutes) LookupRoute(string) (route.Entry, bool) { return route.Entry{}, false }

type noticeTestSessions struct{}

func (noticeTestSessions) Open(uint64, route.Entry) (serversession.OpenResult, error) {
	return serversession.OpenResult{}, serversession.ErrSessionUnavailable
}

func (noticeTestSessions) RoundTrip(uint64, uint64, uint8, []byte) (uint16, []byte, error) {
	return proto.StatusSessionUnavailable, nil, nil
}

func (noticeTestSessions) SendNotice(uint64, uint64, uint8, []byte) error { return nil }

func (noticeTestSessions) CloseConnection(uint64) {}
