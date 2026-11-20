package sessionio

import (
	"testing"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

func TestRuntimeCancelsActiveDataHandlerOnClose(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &cancellableDataHandler{
		started:  make(chan struct{}),
		canceled: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.started:
	case <-time.After(time.Second):
		t.Fatal("cancellable data handler did not start")
	}
	if err := runtime.Close(); err != nil {
		t.Fatalf("close runtime: %v", err)
	}
	select {
	case <-handler.canceled:
	case <-time.After(time.Second):
		t.Fatal("runtime close did not cancel active data handler")
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("runtime returned error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after cancelling data handler")
	}
}

func TestRuntimeDropsInFlightDataResponseAfterSessionClose(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &closeDiscardHandler{
		readStarted:  make(chan struct{}),
		releaseRead:  make(chan struct{}),
		closeStarted: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.readStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}
	conn.enqueueReadPayload(buildPayload(
		proto.OpSessionCloseNotice,
		proto.FlagNotice,
		7,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	))
	select {
	case <-handler.closeStarted:
	case <-time.After(time.Second):
		t.Fatal("session close handler did not start")
	}
	close(handler.releaseRead)

	select {
	case payload := <-conn.writtenFrames:
		t.Fatalf("in-flight data response was written after session close: %x", payload)
	case <-time.After(100 * time.Millisecond):
	}

	if err := runtime.Close(); err != nil {
		t.Fatalf("close runtime: %v", err)
	}
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("runtime did not stop after close discard test")
	}
}

func TestRuntimeHoldsDataBehindSessionCloseBarrier(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &closeBarrierHandler{
		firstReadStarted:  make(chan struct{}),
		secondReadStarted: make(chan struct{}),
		closeStarted:      make(chan struct{}),
		releaseFirstRead:  make(chan struct{}),
		releaseClose:      make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.releaseCloseHandler()
		handler.releaseRead()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after close barrier test")
		}
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.firstReadStarted:
	case <-time.After(time.Second):
		t.Fatal("first read did not start")
	}
	conn.enqueueReadPayload(buildPayload(
		proto.OpSessionCloseNotice,
		proto.FlagNotice,
		7,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	))
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.closeStarted:
	case <-time.After(time.Second):
		t.Fatal("close handler did not start")
	}

	select {
	case <-handler.secondReadStarted:
		t.Fatal("data crossed an active session close barrier")
	case <-time.After(100 * time.Millisecond):
	}

	handler.releaseCloseHandler()
	select {
	case <-handler.secondReadStarted:
	case <-time.After(time.Second):
		t.Fatal("data did not pass the session close barrier after close completed")
	}
}
