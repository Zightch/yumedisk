package storer

import (
	"bytes"
	"errors"
	"net"
	"sync"
	"testing"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

func TestWholeNoticeQueueDoesNotStarveHeartbeat(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	writeStarted := make(chan struct{})
	server := &wholeNoticeTestConn{Conn: serverConn, writeStarted: writeStarted}
	handler := &wholeNoticeTestHandler{
		dataStarted:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := transport.NewRuntime(server, handler)
	whole := &WholeRuntime{
		clientConns: make(map[uint64]*wholeClientConnection),
		noticeGate:  transport.NewNoticeGate(),
	}
	whole.clientConns[41] = &wholeClientConnection{runtime: runtime}

	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
		<-done
	}()

	if err := transport.WriteFrame(clientConn, wholeNoticeTestPayload(proto.OpReadAt, 1, 7)); err != nil {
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
		whole.NotifySessionDataChanged(7, 41)
		close(noticeDone)
	}()
	select {
	case <-noticeDone:
	case <-time.After(200 * time.Millisecond):
		t.Fatal("whole data-changed notice waited for physical writer")
	}

	if err := transport.WriteFrame(clientConn, wholeNoticeTestPayload(proto.OpConnHeartbeat, 2, 0)); err != nil {
		t.Fatalf("write heartbeat request: %v", err)
	}
	select {
	case <-handler.heartbeatSeen:
	case <-time.After(time.Second):
		t.Fatal("heartbeat handler was starved by whole notice forwarding")
	}

	buffer := make([]byte, transport.MaxPayloadSize)
	dataResponse, err := transport.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read data response: %v", err)
	}
	dataHeader, err := proto.ParseHeader(dataResponse)
	if err != nil || dataHeader.OpCode != proto.OpReadAt {
		t.Fatalf("unexpected data response: header=%+v err=%v", dataHeader, err)
	}
	heartbeatResponse, err := transport.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read heartbeat response: %v", err)
	}
	heartbeatHeader, err := proto.ParseHeader(heartbeatResponse)
	if err != nil || heartbeatHeader.OpCode != proto.OpConnHeartbeat || heartbeatHeader.Flags != proto.FlagResponse {
		t.Fatalf("unexpected heartbeat response: header=%+v err=%v", heartbeatHeader, err)
	}
	notice, err := transport.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read data-changed notice: %v", err)
	}
	noticeHeader, err := proto.ParseHeader(notice)
	if err != nil || noticeHeader.OpCode != proto.OpSessionDataChangedNotice || noticeHeader.Flags != proto.FlagNotice {
		t.Fatalf("unexpected data-changed notice: header=%+v err=%v", noticeHeader, err)
	}
}

func TestWholeNoticeGateDoesNotSendDataChangedAfterClose(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	runtime := transport.NewRuntime(serverConn, &wholeNoticeTestHandler{})
	whole := &WholeRuntime{
		clientConns: make(map[uint64]*wholeClientConnection),
		noticeGate:  transport.NewNoticeGate(),
	}
	whole.clientConns[41] = &wholeClientConnection{runtime: runtime}
	defer func() {
		_ = runtime.Close()
		_ = clientConn.Close()
		_ = serverConn.Close()
	}()

	whole.NotifySessionDataChanged(7, 41)
	whole.NotifySessionClosed(
		7,
		41,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonGatewayShutdown),
	)
	whole.NotifySessionDataChanged(7, 41)

	buffer := make([]byte, transport.MaxPayloadSize)
	first, err := transport.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read close notice: %v", err)
	}
	firstHeader, err := proto.ParseHeader(first)
	if err != nil || firstHeader.OpCode != proto.OpSessionCloseNotice || firstHeader.Flags != proto.FlagNotice {
		t.Fatalf("unexpected first notice: header=%+v err=%v", firstHeader, err)
	}

	_ = clientConn.SetReadDeadline(time.Now().Add(50 * time.Millisecond))
	if _, err := transport.ReadFrameInto(clientConn, buffer); err == nil {
		t.Fatal("stale data-changed notice was sent after close")
	}
}

type wholeNoticeTestHandler struct {
	dataStarted   chan struct{}
	heartbeatSeen chan struct{}
	dataOnce      sync.Once
	heartbeatOnce sync.Once
}

func (h *wholeNoticeTestHandler) HandlePayload(payload []byte) ([]byte, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	switch header.OpCode {
	case proto.OpReadAt:
		h.dataOnce.Do(func() { close(h.dataStarted) })
		return proto.BuildResponseWithSessionID(header, proto.StatusOK, header.SessionID, bytes.Repeat([]byte{0xA5}, transport.MaxPayloadSize-proto.HeaderSize)), nil
	case proto.OpConnHeartbeat:
		h.heartbeatOnce.Do(func() { close(h.heartbeatSeen) })
		return proto.BuildSuccessResponse(header, nil), nil
	default:
		return nil, errors.New("unexpected whole notice test opcode")
	}
}

func wholeNoticeTestPayload(opCode uint8, requestID uint64, sessionID uint64) []byte {
	payload := make([]byte, proto.HeaderSize)
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	return payload
}

type wholeNoticeTestConn struct {
	net.Conn
	writeStarted chan struct{}
	writeOnce    sync.Once
}

func (c *wholeNoticeTestConn) Write(payload []byte) (int, error) {
	c.writeOnce.Do(func() { close(c.writeStarted) })
	return c.Conn.Write(payload)
}
