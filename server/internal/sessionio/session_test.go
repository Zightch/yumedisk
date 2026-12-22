package sessionio

import (
	"context"
	"sync/atomic"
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
	activateSession(runtime, 7)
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
	activateSession(runtime, 7)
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

func TestRuntimeRejectsDataDuringSessionClose(t *testing.T) {
	conn := newScriptedConn(false)
	defer conn.Close()

	handler := &closingSessionHandler{
		firstReadStarted:  make(chan struct{}),
		secondReadStarted: make(chan struct{}),
		closeStarted:      make(chan struct{}),
		releaseFirstRead:  make(chan struct{}),
		releaseClose:      make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	activateSession(runtime, 7)
	runtime.SetSessionOwnershipLookup(func(id uint64) bool { return id == 7 })
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.releaseCloseHandler()
		handler.releaseRead()
		conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("runtime did not stop after closing-session test")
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
		t.Fatal("data crossed an active closing-session boundary")
	case <-time.After(100 * time.Millisecond):
	}

	h, err := proto.ParseHeader(conn.readWrittenPayload(t))
	if err != nil || h.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("unexpected response during close: %+v", h)
	}
}

func TestRuntimeWaitSessionDataIdleTracksAdmittedTasks(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &blockingHandler{
		dataStarted:   make(chan struct{}),
		releaseData:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	s := activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.release()
		_ = runtime.Close()
		<-done
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}

	idle := make(chan bool, 1)
	go func() { idle <- runtime.waitDrain(s.ctx, &s.replies) }()
	select {
	case <-idle:
		t.Fatal("wait returned while an admitted data task was in flight")
	case <-time.After(50 * time.Millisecond):
	}

	handler.release()
	select {
	case ok := <-idle:
		if !ok {
			t.Fatal("wait reported runtime stop instead of idle")
		}
	case <-time.After(time.Second):
		t.Fatal("wait did not return after the data task completed")
	}
}

func TestRuntimeWaitSessionDataIdleReturnsOnStop(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	handler := &blockingHandler{
		dataStarted:   make(chan struct{}),
		releaseData:   make(chan struct{}),
		heartbeatSeen: make(chan struct{}),
	}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	s := activateSession(runtime, 7)
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		handler.release()
		_ = conn.Close()
		<-done
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	select {
	case <-handler.dataStarted:
	case <-time.After(time.Second):
		t.Fatal("data handler did not start")
	}

	idle := make(chan bool, 1)
	go func() { idle <- runtime.waitDrain(s.ctx, &s.replies) }()
	deadline := time.Now().Add(time.Second)
	for {
		runtime.sessionMu.Lock()
		waiting := s.replies.idle != nil
		runtime.sessionMu.Unlock()
		if waiting {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("wait did not register before runtime stop")
		}
		time.Sleep(time.Millisecond)
	}
	_ = runtime.Close()
	select {
	case ok := <-idle:
		if ok {
			t.Fatal("wait reported idle after the runtime stopped")
		}
	case <-time.After(time.Second):
		t.Fatal("wait did not return on runtime stop")
	}
}

func TestAdmissionBeforePauseIsBoundToOriginalSession(t *testing.T) {
	r := NewRuntimeWithProfile(newScriptedConn(false), &stubHandler{}, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	original := activateSession(r, 7)
	f := frameclass.Frame{Header: proto.Header{SessionID: 7}}
	if got, status := r.admit(&f); got != original || status != proto.StatusOK || !f.AdmittedBeforePause {
		t.Fatal("admission failed")
	}
	original.phase = pausing
	if _, status := r.admit(&frameclass.Frame{Header: f.Header}); status != proto.StatusSessionPaused {
		t.Fatal("accepted after pause")
	}
	r.CancelSession(7)
	next := activateSession(r, 7)
	f.Enqueued()
	r.complete(&original.replies)
	if original.ctx.Err() == nil || next.forward.pending != 0 || next.replies.pending != 0 {
		t.Fatal("late completion crossed sessions")
	}
}

func activateSession(r *Runtime, id uint64) *transportSession {
	ctx, cancel := context.WithCancel(r.ctx)
	s := &transportSession{ctx: ctx, cancel: cancel, phase: active}
	r.sessions[id] = s
	return s
}

func TestOpenRevokedBeforePublication(t *testing.T) {
	c := newScriptedConn(true)
	r := NewRuntimeWithProfile(c, &stubHandler{responses: [][]byte{proto.BuildResponseWithSessionID(proto.Header{OpCode: proto.OpSessionOpen, RequestID: 1}, proto.StatusOK, 7, nil)}}, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	var owned atomic.Bool
	owned.Store(true)
	r.SetSessionOwnershipLookup(func(id uint64) bool { return id == 7 && owned.Load() })
	if err := r.writer.WritePayload([]byte("blocked")); err != nil {
		t.Fatal(err)
	}
	c.waitFirstFrameStarted(t)
	go r.Run()
	c.enqueueReadPayload(buildPayload(proto.OpSessionOpen, 0, 0, proto.BuildSessionOpenRequestBody(1)))
	deadline := time.Now().Add(time.Second)
	for r.Metrics().ControlResponsesEnqueued == 0 {
		if time.Now().After(deadline) {
			t.Fatal("Open not queued")
		}
		time.Sleep(time.Millisecond)
	}
	owned.Store(false)
	c.releaseFirstFrame()
	_ = c.readWrittenPayload(t)
	h, err := proto.ParseHeader(c.readWrittenPayload(t))
	if err != nil || h.StatusCode != proto.StatusSessionUnavailable || h.SessionID != 0 || r.sessionContext(7) != nil {
		t.Fatalf("stale Open published: %+v %v", h, err)
	}
}

func TestClosedIDsDoNotAccumulate(t *testing.T) {
	r := NewRuntimeWithProfile(newScriptedConn(false), &stubHandler{}, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	for id := uint64(1); id <= 1024; id++ {
		activateSession(r, id)
		if !r.CancelSession(id) || r.CancelSession(id) {
			t.Fatal("duplicate close")
		}
		if err := r.NotifyDataChanged(id); err != nil {
			t.Fatal(err)
		}
		if _, status := r.admit(&frameclass.Frame{Header: proto.Header{SessionID: id}}); status != proto.StatusSessionUnavailable {
			t.Fatal("stale id admitted")
		}
	}
	if len(r.sessions) != 0 {
		t.Fatal("retained closed sessions")
	}
}

func TestCloseDropsOnlyQueuedChangesForThatSession(t *testing.T) {
	conn := newScriptedConn(true)
	r := NewRuntimeWithProfile(conn, &stubHandler{}, frameclass.ClientFacingProfile, 0)
	defer r.Close()
	activateSession(r, 7)
	activateSession(r, 8)
	if err := r.NotifyDataChanged(7); err != nil {
		t.Fatal(err)
	}
	conn.waitFirstFrameStarted(t)
	for _, id := range []uint64{7, 8, 7} {
		if err := r.NotifyDataChanged(id); err != nil {
			t.Fatal(err)
		}
	}
	if err := r.NotifyClosed(7, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)); err != nil {
		t.Fatal(err)
	}
	conn.releaseFirstFrame()
	for _, want := range []struct {
		op uint8
		id uint64
	}{
		{proto.OpSessionDataChangedNotice, 7},
		{proto.OpSessionCloseNotice, 7},
		{proto.OpSessionDataChangedNotice, 8},
	} {
		got, err := proto.ParseHeader(conn.readWrittenPayload(t))
		if err != nil || got.OpCode != want.op || got.SessionID != want.id {
			t.Fatalf("unexpected notice %+v; want %+v", got, want)
		}
	}
}
