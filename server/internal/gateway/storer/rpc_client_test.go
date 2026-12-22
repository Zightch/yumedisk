package storer

import (
	"context"
	"io"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
)

func buildPayload(opCode uint8, flags uint8, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	requestID := uint64(1)
	if flags == proto.FlagNotice {
		requestID = 0
	}
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		Flags:           flags,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

func TestConnectionRoundTripTimesOutWithoutResponse(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	conn := newConnectionWithWriteTimeout(7, serverConn, 0)
	done := make(chan error, 1)
	go func() {
		_, err := conn.roundTrip(context.Background(), proto.OpLinkHeartbeat, 0, proto.BuildLinkHeartbeatBody(1), rpcOptions{heartbeatTimeout: 20 * time.Millisecond})
		done <- err
	}()

	buffer := make([]byte, frame.MaxPayloadSize)
	request, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read outbound request: %v", err)
	}
	header, err := proto.ParseHeader(request)
	if err != nil {
		t.Fatalf("parse outbound request: %v", err)
	}
	if header.OpCode != proto.OpLinkHeartbeat {
		t.Fatalf("unexpected outbound op: %d", header.OpCode)
	}

	select {
	case err := <-done:
		if err == nil {
			t.Fatal("expected timeout error")
		}
	case <-time.After(200 * time.Millisecond):
		t.Fatal("round trip did not time out")
	}
}

func TestConnectionRoundTripContextCancellationDiscardsLateResponse(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	conn := newConnectionWithWriteTimeout(11, serverConn, 0)
	ctx, cancel := context.WithCancel(context.Background())
	result := make(chan error, 1)
	go func() {
		_, err := conn.roundTrip(ctx, proto.OpReadAt, 77, []byte{1}, rpcOptions{})
		result <- err
	}()

	buffer := make([]byte, frame.MaxPayloadSize)
	request, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read outbound request: %v", err)
	}
	requestHeader, err := proto.ParseHeader(request)
	if err != nil {
		t.Fatalf("parse outbound request: %v", err)
	}
	cancel()

	select {
	case err := <-result:
		if err == nil || err != context.Canceled {
			t.Fatalf("unexpected cancellation error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("context cancellation did not release round trip")
	}

	conn.handleResponse(requestHeader, nil)
	conn.pendingMu.Lock()
	pendingCount := len(conn.pending)
	conn.pendingMu.Unlock()
	if pendingCount != 0 {
		t.Fatalf("late response restored cancelled pending request: %d", pendingCount)
	}
}

func TestConnectionClosePendingReleasesAllRoundTrips(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	conn := newConnectionWithWriteTimeout(8, serverConn, 0)
	results := make(chan error, 2)
	go func() {
		_, err := conn.roundTrip(context.Background(), proto.OpReadAt, 77, []byte{1}, rpcOptions{})
		results <- err
	}()
	go func() {
		_, err := conn.roundTrip(context.Background(), proto.OpReadAt, 77, []byte{2}, rpcOptions{})
		results <- err
	}()

	deadline := time.Now().Add(time.Second)
	for {
		conn.pendingMu.Lock()
		pendingCount := len(conn.pending)
		conn.pendingMu.Unlock()
		if pendingCount == 2 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("pending round trips did not register: got=%d", pendingCount)
		}
		time.Sleep(time.Millisecond)
	}

	conn.closePending()
	for index := 0; index < 2; index++ {
		select {
		case err := <-results:
			if err == nil || err.Error() != "storer connection closed" {
				t.Fatalf("round trip %d returned unexpected error: %v", index, err)
			}
		case <-time.After(time.Second):
			t.Fatalf("round trip %d was not released", index)
		}
	}
}

func TestConnectionWriterFailureReleasesPendingRoundTrip(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()

	conn := newConnectionWithWriteTimeout(10, serverConn, 0)
	result := make(chan error, 1)
	go func() {
		_, err := conn.roundTrip(context.Background(), proto.OpReadAt, 77, []byte{1}, rpcOptions{})
		result <- err
	}()

	deadline := time.Now().Add(time.Second)
	for {
		conn.pendingMu.Lock()
		pendingCount := len(conn.pending)
		conn.pendingMu.Unlock()
		if pendingCount == 1 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("pending round trip did not register: got=%d", pendingCount)
		}
		time.Sleep(time.Millisecond)
	}

	if err := clientConn.Close(); err != nil {
		t.Fatalf("close peer connection: %v", err)
	}
	select {
	case err := <-result:
		if err == nil || err.Error() != "storer connection closed" {
			t.Fatalf("round trip returned unexpected error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("writer failure did not release pending round trip")
	}
}

func TestConnectionSendUrgentControlRejectsBusinessFrames(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	conn := newConnectionWithWriteTimeout(9, serverConn, 0)
	if err := conn.writer.WriteUrgentControl(buildPayload(proto.OpWriteAt, 0, 77, []byte{1, 2, 3})); err == nil {
		t.Fatal("expected sendUrgentControl to reject write payload")
	}
}

func TestCancelledOpenReleasesLateSuccess(t *testing.T) {
	local, peer := net.Pipe()
	defer peer.Close()
	c := newConnectionWithWriteTimeout(1, local, 0)
	defer c.closePending()
	_ = peer.SetDeadline(time.Now().Add(2 * time.Second))
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	done := make(chan error, 1)
	accepted := make(chan uint64, 1)
	go func() {
		_, err := c.roundTrip(ctx, proto.OpSessionOpen, 0, nil, rpcOptions{accept: func(id uint64) { accepted <- id }})
		done <- err
	}()
	request := readRPCHeader(t, peer)
	cancel()
	select {
	case err := <-done:
		if err != context.Canceled {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("Open waited for upstream after cancel")
	}
	response := proto.BuildResponseWithSessionID(request, proto.StatusOK, 77, nil)
	h, _ := proto.ParseHeader(response)
	if id := c.handleResponse(h, nil); id != 0 {
		t.Fatal("late success treated as corruption")
	}
	select {
	case <-accepted:
		t.Fatal("accepted a cancelled Open")
	default:
	}
	if h = readRPCHeader(t, peer); h.OpCode != proto.OpSessionCloseNotice || h.SessionID != 77 || h.Flags != proto.FlagNotice {
		t.Fatalf("missing compensating close: %+v", h)
	}
	c.pendingMu.Lock()
	defer c.pendingMu.Unlock()
	if len(c.pending) != 0 {
		t.Fatal("orphaned pending Open")
	}
}

func readRPCHeader(t *testing.T, peer net.Conn) proto.Header {
	t.Helper()
	_ = peer.SetReadDeadline(time.Now().Add(2 * time.Second))
	buf, err := frame.ReadFrameInto(peer, make([]byte, frame.MaxPayloadSize))
	if err != nil {
		t.Fatal(err)
	}
	h, err := proto.ParseHeader(buf)
	if err != nil {
		t.Fatal(err)
	}
	return h
}

func TestCancelledOpenBeforeWriterSelection(t *testing.T) {
	local, peer := net.Pipe()
	defer peer.Close()
	c := newConnectionWithWriteTimeout(1, local, 0)
	defer c.closePending()
	// Hold the physical writer on the preceding urgent frame.
	marker := buildPayload(proto.OpSessionDescribe, 0, 7, nil)
	if err := c.writer.WriteUrgentControl(marker); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	_, err := c.roundTrip(ctx, proto.OpSessionOpen, 0, nil, rpcOptions{
		enqueued: cancel,
		accept:   func(uint64) { t.Error("cancelled Open published") },
	})
	if err != context.Canceled {
		t.Fatal(err)
	}
	c.pendingMu.Lock()
	pending := len(c.pending)
	c.pendingMu.Unlock()
	if pending != 0 {
		t.Fatal("unsent Open retained a pending RPC")
	}
	if err := c.writer.WriteUrgentControl(marker); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		if h := readRPCHeader(t, peer); h.OpCode != proto.OpSessionDescribe {
			t.Fatalf("cancelled Open reached wire: %+v", h)
		}
	}
}

func TestOpenCancelledDuringResponseHandoff(t *testing.T) {
	local, peer := net.Pipe()
	defer peer.Close()
	c := newConnectionWithWriteTimeout(1, local, 0)
	defer c.closePending()
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	done := make(chan rpcReply, 1)
	var accepted uint64
	go func() {
		reply, err := c.roundTrip(ctx, proto.OpSessionOpen, 0, nil, rpcOptions{accept: func(id uint64) {
			accepted = id
			cancel()
		}})
		if err != nil {
			t.Errorf("lost handoff: %v", err)
		}
		done <- reply
	}()
	request := readRPCHeader(t, peer)
	response := proto.BuildResponseWithSessionID(request, proto.StatusOK, 77, nil)
	h, _ := proto.ParseHeader(response)
	c.handleResponse(h, nil)
	select {
	case reply := <-done:
		got := reply.header
		if got.SessionID != 77 || accepted != 77 {
			t.Fatalf("handoff: %+v, accepted=%d", got, accepted)
		}
	case <-time.After(time.Second):
		t.Fatal("Open handoff blocked")
	}
}

func TestHeartbeatRejectsWrongNonce(t *testing.T) {
	local, peer := net.Pipe()
	defer peer.Close()
	c := newConnectionWithWriteTimeout(1, local, 0)
	defer c.closePending()
	c.registered.Store(true)
	c.startHeartbeat(time.Millisecond, 5*time.Second)
	req := readRPCHeader(t, peer)
	if req.OpCode != proto.OpLinkHeartbeat {
		t.Fatal("missing heartbeat")
	}
	req.Flags = proto.FlagResponse
	if err := peer.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatal(err)
	}
	c.handleResponse(req, proto.BuildLinkHeartbeatBody(12345))
	if n, err := peer.Read(make([]byte, 1)); n != 0 || err != io.EOF {
		t.Fatalf("link remained active after mismatched heartbeat: n=%d err=%v", n, err)
	}
}
