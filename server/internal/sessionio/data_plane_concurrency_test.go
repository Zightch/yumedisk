package sessionio

import (
	"context"
	"net"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

// probeHandler models a data-plane handler whose per-request cost is dominated
// by something that blocks the worker (network round trip, disk IO).
type probeHandler struct {
	cost   time.Duration
	active atomic.Int32
	peak   atomic.Int32
}

func (h *probeHandler) HandleFrame(_ context.Context, frame frameclass.Frame) ([]byte, error) {
	active := h.active.Add(1)
	for {
		peak := h.peak.Load()
		if active <= peak || h.peak.CompareAndSwap(peak, active) {
			break
		}
	}
	time.Sleep(h.cost)
	h.active.Add(-1)

	header := frame.Header
	response := make([]byte, proto.HeaderSize)
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          header.OpCode,
		Flags:           proto.FlagResponse,
		RequestID:       header.RequestID,
		SessionID:       header.SessionID,
		StatusCode:      proto.StatusOK,
	}, response)
	return response, nil
}

func probeRequest(opCode uint8, requestID uint64, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

func runProbe(t *testing.T, opCode uint8, depth int, cost time.Duration) (float64, int32) {
	t.Helper()
	serverConn, clientConn := net.Pipe()
	handler := &probeHandler{cost: cost}
	runtime := NewRuntimeWithProfile(serverConn, handler, frameclass.StorerLinkProfile, 0)
	activateSession(runtime, 7)
	done := make(chan struct{})
	go func() {
		_ = runtime.Run()
		close(done)
	}()
	defer func() {
		_ = runtime.Close()
		_ = clientConn.Close()
		<-done
	}()

	const rounds = 200
	sessionID := uint64(7)
	var body []byte
	if opCode == proto.OpReadAt {
		body = proto.BuildReadBody(0, 4)
	} else {
		body = append(proto.BuildReadWriteBody(0, 4), make([]byte, 4096)...)
	}

	// Warm up so the runtime goroutines are scheduled and the pipe is live.
	for index := 0; index < depth; index++ {
		if err := frame.WriteFrame(clientConn, probeRequest(opCode, uint64(index+1), sessionID, body)); err != nil {
			t.Fatalf("warmup write: %v", err)
		}
	}
	buffer := make([]byte, frame.MaxPayloadSize)
	for index := 0; index < depth; index++ {
		if _, err := frame.ReadFrameInto(clientConn, buffer); err != nil {
			t.Fatalf("warmup read: %v", err)
		}
	}

	start := time.Now()
	requestID := uint64(1000)
	for round := 0; round < rounds; round += depth {
		for index := 0; index < depth; index++ {
			requestID++
			if err := frame.WriteFrame(clientConn, probeRequest(opCode, requestID, sessionID, body)); err != nil {
				t.Fatalf("write: %v", err)
			}
		}
		for index := 0; index < depth; index++ {
			if _, err := frame.ReadFrameInto(clientConn, buffer); err != nil {
				t.Fatalf("read: %v", err)
			}
		}
	}
	elapsed := time.Since(start)
	return float64(rounds) / elapsed.Seconds(), handler.peak.Load()
}

// 读之间可以并行，所以 offered depth 越大，同时在 handler 里的请求越多；写仍然
// 按 session 串行（写等本 session 已准入的读排空，且同一时刻只进一个），这是
// 数据面的顺序语义，不能随 worker 数一起放大。
func TestDataPlaneRunsReadsConcurrentlyAndWritesSerially(t *testing.T) {
	const cost = time.Millisecond

	readIOPS, readPeak := runProbe(t, proto.OpReadAt, 8, cost)
	if readPeak < 4 {
		t.Fatalf("reads should overlap: peak=%d iops=%.1f", readPeak, readIOPS)
	}

	writeIOPS, writePeak := runProbe(t, proto.OpWriteAt, 8, cost)
	if writePeak != 1 {
		t.Fatalf("writes must stay serialized per session: peak=%d iops=%.1f", writePeak, writeIOPS)
	}
	if readIOPS < writeIOPS*2 {
		t.Fatalf(
			"read throughput should exceed serialized writes: read=%.1f write=%.1f",
			readIOPS,
			writeIOPS,
		)
	}

	t.Logf(
		"read iops=%.1f peak=%d, write iops=%.1f peak=%d",
		readIOPS,
		readPeak,
		writeIOPS,
		writePeak,
	)
}
