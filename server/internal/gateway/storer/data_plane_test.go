package storer

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

func TestDataPlaneRoundTripPassesThroughOpaqueRequestStatusAndResponse(t *testing.T) {
	t.Parallel()

	registry := NewRegistry()
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	conn := registry.AttachConnectionWithWriteTimeout(7, serverConn, 0)

	requestBody := []byte{0x10, 0x20, 0x30, 0x40, 0x50}
	responseBody := []byte{0xAA, 0xBB, 0xCC, 0xDD}
	errCh := make(chan error, 1)
	pumpErrCh := make(chan error, 1)
	go func() {
		buffer := make([]byte, frame.MaxPayloadSize)
		payload, err := frame.ReadFrameInto(serverConn, buffer)
		if err != nil {
			conn.closePending()
			pumpErrCh <- fmt.Errorf("read inbound route response: %w", err)
			return
		}
		header, err := proto.ParseHeader(payload)
		if err != nil {
			conn.closePending()
			pumpErrCh <- fmt.Errorf("parse inbound route response: %w", err)
			return
		}
		conn.handleResponse(header, payload[proto.HeaderSize:])
		pumpErrCh <- nil
	}()
	go func() {
		buffer := make([]byte, frame.MaxPayloadSize)
		req, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			_ = clientConn.Close()
			errCh <- fmt.Errorf("read route request: %w", err)
			return
		}
		header, err := proto.ParseHeader(req)
		if err != nil {
			_ = clientConn.Close()
			errCh <- fmt.Errorf("parse route request: %w", err)
			return
		}
		if err := proto.ValidateRequestHeader(header); err != nil {
			_ = clientConn.Close()
			errCh <- fmt.Errorf("validate route request: %w", err)
			return
		}
		if header.OpCode != proto.OpWriteAt {
			_ = clientConn.Close()
			errCh <- fmt.Errorf("unexpected route request op: %d", header.OpCode)
			return
		}
		if header.SessionID != 99 {
			_ = clientConn.Close()
			errCh <- fmt.Errorf("unexpected route session id: %d", header.SessionID)
			return
		}
		if !bytes.Equal(req[proto.HeaderSize:], requestBody) {
			_ = clientConn.Close()
			errCh <- fmt.Errorf("unexpected route request body: got=%v want=%v", req[proto.HeaderSize:], requestBody)
			return
		}

		resp := make([]byte, proto.HeaderSize+len(responseBody))
		proto.EncodeHeader(proto.Header{
			ProtocolVersion: proto.ProtocolVersion,
			HeaderLen:       proto.HeaderSize,
			OpCode:          proto.OpWriteAt,
			Flags:           proto.FlagResponse,
			StatusCode:      0x7E01,
			RequestID:       header.RequestID,
			SessionID:       header.SessionID,
		}, resp)
		copy(resp[proto.HeaderSize:], responseBody)
		if err := frame.WriteFrame(clientConn, resp); err != nil {
			errCh <- fmt.Errorf("write route response: %w", err)
			return
		}
		errCh <- nil
	}()

	status, body, err := registry.DataPlane().Forward(context.Background(), 7, 99, frameclass.Frame{Header: proto.Header{OpCode: proto.OpWriteAt}, Body: requestBody})
	if err != nil {
		t.Fatalf("round trip: %v", err)
	}
	if status != 0x7E01 {
		t.Fatalf("unexpected passthrough status: %d", status)
	}
	if !bytes.Equal(body, responseBody) {
		t.Fatalf("unexpected passthrough response body: got=%v want=%v", body, responseBody)
	}
	if err := <-pumpErrCh; err != nil {
		t.Fatal(err)
	}
	if err := <-errCh; err != nil {
		t.Fatal(err)
	}
}

func TestDataPlaneCloseSessionPassesThroughOpaqueBody(t *testing.T) {
	t.Parallel()

	registry := NewRegistry()
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	registry.AttachConnectionWithWriteTimeout(8, serverConn, 0)

	noticeBody := []byte{0xFE, 0xED, 0xFA}
	errCh := make(chan error, 1)
	go func() {
		buffer := make([]byte, frame.MaxPayloadSize)
		payload, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			errCh <- fmt.Errorf("read route notice: %w", err)
			return
		}
		header, err := proto.ParseHeader(payload)
		if err != nil {
			errCh <- fmt.Errorf("parse route notice: %w", err)
			return
		}
		if err := proto.ValidateNoticeHeader(header); err != nil {
			errCh <- fmt.Errorf("validate route notice: %w", err)
			return
		}
		if header.OpCode != proto.OpSessionCloseNotice {
			errCh <- fmt.Errorf("unexpected route notice op: %d", header.OpCode)
			return
		}
		if header.SessionID != 123 {
			errCh <- fmt.Errorf("unexpected route notice session id: %d", header.SessionID)
			return
		}
		if !bytes.Equal(payload[proto.HeaderSize:], noticeBody) {
			errCh <- fmt.Errorf("unexpected route notice body: got=%v want=%v", payload[proto.HeaderSize:], noticeBody)
			return
		}
		errCh <- nil
	}()

	if err := registry.DataPlane().CloseSession(8, 123, noticeBody); err != nil {
		t.Fatalf("send notice: %v", err)
	}
	if err := <-errCh; err != nil {
		t.Fatal(err)
	}
}

func TestDataPlaneSendsControlFramesOnUrgentQueue(t *testing.T) {
	t.Parallel()

	registry := NewRegistry()
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	conn := registry.AttachConnectionWithWriteTimeout(11, serverConn, 0)

	respondErr := make(chan error, 1)
	go func() {
		buffer := make([]byte, frame.MaxPayloadSize)
		for {
			req, err := frame.ReadFrameInto(clientConn, buffer)
			if err != nil {
				return
			}
			header, err := proto.ParseHeader(req)
			if err != nil {
				respondErr <- fmt.Errorf("parse route request: %w", err)
				return
			}
			conn.handleResponse(header, nil)
		}
	}()

	// Every opcode the writer classifies as urgent control must leave the
	// gateway on the urgent lane, not the normal business queue. SessionPause is
	// deliberately excluded: it travels on the normal FIFO lane so it is written
	// after every earlier data frame.
	controlOps := []uint8{
		proto.OpSessionDescribe,
		proto.OpSessionResume,
		proto.OpCompactRenegotiate,
	}
	for _, opCode := range controlOps {
		before := conn.writer.Snapshot().UrgentWritesStarted
		if _, _, err := registry.DataPlane().Forward(context.Background(), 11, 42, frameclass.Frame{Header: proto.Header{OpCode: opCode}, Body: nil}); err != nil {
			t.Fatalf("control op %d round trip: %v", opCode, err)
		}
		if after := conn.writer.Snapshot().UrgentWritesStarted; after != before+1 {
			t.Fatalf("control op %d did not use the urgent queue: urgent writes %d -> %d", opCode, before, after)
		}
	}

	before := conn.writer.Snapshot().UrgentWritesStarted
	if _, _, err := registry.DataPlane().Forward(context.Background(), 11, 42, frameclass.Frame{Header: proto.Header{OpCode: proto.OpSessionPause}, Body: nil}); err != nil {
		t.Fatalf("pause round trip: %v", err)
	}
	if after := conn.writer.Snapshot().UrgentWritesStarted; after != before {
		t.Fatalf("pause used the urgent queue: urgent writes %d -> %d", before, after)
	}

	before = conn.writer.Snapshot().UrgentWritesStarted
	if _, _, err := registry.DataPlane().Forward(context.Background(), 11, 42, frameclass.Frame{Header: proto.Header{OpCode: proto.OpWriteAt}, Body: []byte{1, 2, 3, 4}}); err != nil {
		t.Fatalf("business round trip: %v", err)
	}
	if after := conn.writer.Snapshot().UrgentWritesStarted; after != before {
		t.Fatalf("business frame used the urgent queue: urgent writes %d -> %d", before, after)
	}

	select {
	case err := <-respondErr:
		t.Fatal(err)
	default:
	}
}

func TestDataPlaneSendsPauseAfterEarlierNormalFrames(t *testing.T) {
	t.Parallel()

	registry := NewRegistry()
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	conn := registry.AttachConnectionWithWriteTimeout(12, serverConn, 0)

	first := buildPayload(proto.OpWriteAt, 0, 42, []byte{1})
	second := buildPayload(proto.OpWriteAt, 0, 42, []byte{2})
	if err := conn.writer.WritePayload(first); err != nil {
		t.Fatalf("enqueue first normal frame: %v", err)
	}
	if err := conn.writer.WritePayload(second); err != nil {
		t.Fatalf("enqueue second normal frame: %v", err)
	}

	pauseDone := make(chan error, 1)
	go func() {
		_, _, err := registry.DataPlane().Forward(context.Background(), 12, 42, frameclass.Frame{Header: proto.Header{OpCode: proto.OpSessionPause}, Body: nil})
		pauseDone <- err
	}()

	buffer := make([]byte, frame.MaxPayloadSize)
	for index, want := range [][]byte{first, second} {
		payload, err := frame.ReadFrameInto(clientConn, buffer)
		if err != nil {
			t.Fatalf("read normal frame %d: %v", index, err)
		}
		if !bytes.Equal(payload, want) {
			t.Fatalf("normal frame %d reordered: got=%v want=%v", index, payload, want)
		}
	}
	pausePayload, err := frame.ReadFrameInto(clientConn, buffer)
	if err != nil {
		t.Fatalf("read pause frame: %v", err)
	}
	pauseHeader, err := proto.ParseHeader(pausePayload)
	if err != nil {
		t.Fatalf("parse pause frame: %v", err)
	}
	if pauseHeader.OpCode != proto.OpSessionPause {
		t.Fatalf("pause overtook earlier normal frames: op=%d", pauseHeader.OpCode)
	}
	conn.handleResponse(pauseHeader, nil)
	select {
	case err := <-pauseDone:
		if err != nil {
			t.Fatalf("pause round trip: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("pause round trip did not complete")
	}
}

func TestDataPlaneCloseNoticeDoesNotWaitForFullUrgentQueue(t *testing.T) {
	t.Parallel()

	registry := NewRegistry()
	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()
	conn := registry.AttachConnectionWithWriteTimeout(9, serverConn, 0)

	body := proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)
	if err := conn.writer.WriteUrgentControl(proto.BuildNotice(
		proto.OpSessionCloseNotice,
		1,
		body,
	)); err != nil {
		t.Fatalf("enqueue current close notice: %v", err)
	}
	var frameHeader [4]byte
	if _, err := io.ReadFull(clientConn, frameHeader[:]); err != nil {
		t.Fatalf("read current frame header: %v", err)
	}

	queueFull := false
	for index := 0; index < 64; index++ {
		if err := registry.DataPlane().CloseSession(9, uint64(index+1), body); err != nil {
			if !errors.Is(err, writer.ErrOutputQueueFull) {
				t.Fatalf("enqueue close notice %d: %v", index, err)
			}
			queueFull = true
			break
		}
	}
	if !queueFull {
		t.Fatal("urgent queue did not become full")
	}

	select {
	case <-conn.writer.Done():
	case <-time.After(200 * time.Millisecond):
		t.Fatal("failed close did not tear down the affected link")
	}
	if _, err := clientConn.Read(make([]byte, 1)); err == nil {
		t.Fatal("link remained usable after lost close")
	}
}
