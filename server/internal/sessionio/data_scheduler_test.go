package sessionio

import (
	"context"
	"errors"
	"testing"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/writer"
)

func TestRuntimeAcceptsNextDataFrameWhilePreviousResponseIsBlocked(t *testing.T) {
	conn := newScriptedConn(true)
	defer conn.Close()

	handler := &pipelineHandler{dataSeen: make(chan struct{})}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	conn.waitFirstFrameStarted(t)
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))

	select {
	case <-handler.dataSeen:
	case <-time.After(200 * time.Millisecond):
		conn.releaseFirstFrame()
		conn.Close()
		<-done
		t.Fatal("second data frame was blocked behind the first physical response")
	}

	conn.releaseFirstFrame()
	first := conn.readWrittenPayload(t)
	second := conn.readWrittenPayload(t)
	for _, payload := range [][]byte{first, second} {
		header, err := proto.ParseHeader(payload)
		if err != nil {
			t.Fatalf("parse response: %v", err)
		}
		if header.OpCode != proto.OpReadAt || header.Flags != proto.FlagResponse {
			t.Fatalf("unexpected response header: %+v", header)
		}
	}

	conn.Close()
	select {
	case err := <-done:
		if err != nil && !errors.Is(err, writer.ErrConnectionClosed) {
			t.Fatalf("runtime returned error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after pipeline test")
	}
}

func TestRuntimeRunsConsecutiveReadsInParallel(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &parallelReadHandler{
		started:     make(chan struct{}),
		secondStart: make(chan struct{}),
		release:     make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		close(handler.release)
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after parallel read test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.started:
	case <-time.After(time.Second):
		t.Fatal("first read did not start")
	}
	select {
	case <-handler.secondStart:
	case <-time.After(time.Second):
		t.Fatal("second read did not start while first read was active")
	}
}

func TestRuntimeSerializesWritesWithinOneSession(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &orderedWriteHandler{
		firstStarted:  make(chan struct{}),
		secondStarted: make(chan struct{}),
		releaseFirst:  make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.release()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after ordered write test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpWriteAt, 0, 7, append(proto.BuildReadWriteBody(0, 4), []byte{1, 2, 3, 4}...)))
	select {
	case <-handler.firstStarted:
	case <-time.After(time.Second):
		t.Fatal("first write did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpWriteAt, 0, 7, append(proto.BuildReadWriteBody(0, 4), []byte{1, 2, 3, 4}...)))
	select {
	case <-handler.secondStarted:
		t.Fatal("second write started before first write completed")
	case <-time.After(100 * time.Millisecond):
	}

	handler.release()
	select {
	case <-handler.secondStarted:
	case <-time.After(time.Second):
		t.Fatal("second write did not start after first write completed")
	}
}

func TestRuntimeDoesNotRunReadBeforePreviousWriteCompletes(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &writeReadBarrierHandler{
		writeStarted: make(chan struct{}),
		readStarted:  make(chan struct{}),
		releaseWrite: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.release()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after read-after-write barrier test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpWriteAt, 0, 7, append(proto.BuildReadWriteBody(0, 4), []byte{1, 2, 3, 4}...)))
	select {
	case <-handler.writeStarted:
	case <-time.After(time.Second):
		t.Fatal("write did not start")
	}
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))

	select {
	case <-handler.readStarted:
		t.Fatal("read started before the previous write completed")
	case <-time.After(100 * time.Millisecond):
	}

	handler.release()
	select {
	case <-handler.readStarted:
	case <-time.After(time.Second):
		t.Fatal("read did not start after the previous write completed")
	}
}

type busyWorkerPeer struct {
	started chan uint64
	release chan struct{}
}

func (p *busyWorkerPeer) HandleFrame(ctx context.Context, f frameclass.Frame) ([]byte, error) {
	if f.Header.OpCode == proto.OpConnHeartbeat {
		return proto.BuildSuccessResponse(f.Header, nil), nil
	}
	p.started <- f.Header.SessionID
	select {
	case <-p.release:
	case <-ctx.Done():
	}
	return nil, nil
}

func TestHeartbeatWhenAllDataWorkersAreBusy(t *testing.T) {
	conn := newScriptedConn(false)
	peer := &busyWorkerPeer{make(chan uint64, dataWorkerCapacity+1), make(chan struct{})}
	r := NewRuntimeWithProfile(conn, peer, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	activateSession(r, 7)
	activateSession(r, 8)
	go r.Run()
	read := func(id uint64) {
		conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, id, proto.BuildReadBody(0, 1)))
	}
	wait := func(want uint64) {
		t.Helper()
		select {
		case id := <-peer.started:
			if id != want {
				t.Fatalf("started session %d, want %d", id, want)
			}
		case <-time.After(time.Second):
			t.Fatal("data worker did not advance")
		}
	}
	for range dataWorkerCapacity {
		read(7)
		wait(7)
	}
	read(8)
	conn.enqueueReadPayload(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	h, err := proto.ParseHeader(conn.readWrittenPayload(t))
	if err != nil || h.OpCode != proto.OpConnHeartbeat {
		t.Fatalf("heartbeat: %+v %v", h, err)
	}
	select {
	case <-peer.started:
		t.Fatal("data exceeded worker limit")
	default:
	}
	close(peer.release)
	wait(8)
}
