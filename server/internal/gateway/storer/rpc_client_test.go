package storer

import (
	"context"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/writer"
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
	payload := make([]byte, proto.HeaderSize+proto.LinkHeartbeatBodySize)
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpLinkHeartbeat,
		RequestID:       1,
	}, payload)
	copy(payload[proto.HeaderSize:], proto.BuildLinkHeartbeatBody(1))

	done := make(chan error, 1)
	go func() {
		_, err := conn.roundTripUrgentControlWithTimeout(payload, 20*time.Millisecond)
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
		_, err := conn.roundTripWithContext(ctx, buildPayload(proto.OpReadAt, 1, 77, []byte{1}))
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

	conn.handleResponse(requestHeader, proto.BuildSuccessResponse(requestHeader, nil))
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
		_, err := conn.roundTrip(buildPayload(proto.OpReadAt, 1, 77, []byte{1}))
		results <- err
	}()
	go func() {
		_, err := conn.roundTrip(buildPayload(proto.OpReadAt, 2, 77, []byte{2}))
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
		_, err := conn.roundTrip(buildPayload(proto.OpReadAt, 1, 77, []byte{1}))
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

func TestValidateUrgentControlPayloadAcceptsConfiguredControlFrames(t *testing.T) {
	t.Parallel()

	allowed := [][]byte{
		buildPayload(proto.OpSessionOpen, 0, 0, nil),
		buildPayload(proto.OpSessionOpen, proto.FlagResponse, 77, nil),
		buildPayload(proto.OpSessionDescribe, 0, 77, nil),
		buildPayload(proto.OpSessionDescribe, proto.FlagResponse, 77, nil),
		buildPayload(proto.OpLinkHeartbeat, 0, 0, proto.BuildLinkHeartbeatBody(1)),
		buildPayload(proto.OpLinkHeartbeat, proto.FlagResponse, 0, proto.BuildLinkHeartbeatBody(1)),
		buildPayload(proto.OpSessionCloseNotice, proto.FlagNotice, 77, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)),
	}
	for _, payload := range allowed {
		if err := writer.ValidateUrgentControlPayload(payload); err != nil {
			t.Fatalf("expected control payload to pass gate: %v", err)
		}
	}

	disallowed := [][]byte{
		buildPayload(proto.OpWriteAt, 0, 77, []byte{1, 2, 3}),
		buildPayload(proto.OpReadAt, 0, 77, []byte{1, 2, 3}),
		buildPayload(proto.OpSessionDataChangedNotice, proto.FlagNotice, 77, nil),
	}
	for _, payload := range disallowed {
		if err := writer.ValidateUrgentControlPayload(payload); err == nil {
			t.Fatal("expected business payload to fail urgent gate")
		}
	}
}

func TestConnectionSendUrgentControlRejectsBusinessFrames(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	conn := newConnectionWithWriteTimeout(9, serverConn, 0)
	if err := conn.sendUrgentControl(buildPayload(proto.OpWriteAt, 0, 77, []byte{1, 2, 3})); err == nil {
		t.Fatal("expected sendUrgentControl to reject write payload")
	}
}
