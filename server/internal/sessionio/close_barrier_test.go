package sessionio

import (
	"context"
	"sync"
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

type blockingCloseHandler struct {
	started chan struct{}
	release chan struct{}
	once    sync.Once
}

func (h *blockingCloseHandler) HandleFrame(frame frameclass.Frame) ([]byte, error) {
	h.once.Do(func() { close(h.started) })
	<-h.release
	return nil, nil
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
	go func() { idle <- runtime.waitSessionDataIdle(runtime.ctx, 7) }()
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
	go func() { idle <- runtime.waitSessionDataIdle(runtime.ctx, 7) }()
	deadline := time.Now().Add(time.Second)
	for {
		runtime.barrierMu.Lock()
		_, waiting := runtime.dataIdleWaiters[7]
		runtime.barrierMu.Unlock()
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

func TestRuntimeDataAdmissionObserverSeesPauseOrder(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(false)
	defer conn.Close()
	handler := &stubHandler{}
	runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
	var mu sync.Mutex
	var admitted []bool
	ctx, cancel := context.WithCancel(runtime.ctx)
	runtime.sessions[7] = &sessionControl{ctx: ctx, cancel: cancel}
	runtime.SetDataAdmissionObserver(func(_ uint64, admittedBeforePause bool) {
		mu.Lock()
		admitted = append(admitted, admittedBeforePause)
		mu.Unlock()
	})
	done := make(chan error, 1)
	go func() { done <- runtime.Run() }()
	defer func() {
		_ = runtime.Close()
		<-done
	}()

	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))
	conn.enqueueReadPayload(buildPayload(proto.OpSessionPause, 0, 7, nil))
	conn.enqueueReadPayload(buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 4096)))

	deadline := time.Now().Add(time.Second)
	for {
		mu.Lock()
		got := append([]bool(nil), admitted...)
		mu.Unlock()
		if len(got) >= 2 {
			if !got[0] || got[1] {
				t.Fatalf("unexpected admission order: %v", got)
			}
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("admission observer was not called for both frames: %v", got)
		}
		time.Sleep(time.Millisecond)
	}
}

func waitForCloseBarriersEmpty(t *testing.T, runtime *Runtime) {
	t.Helper()
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		runtime.barrierMu.Lock()
		empty := len(runtime.closeBarriers) == 0 && len(runtime.dataPending) == 0
		runtime.barrierMu.Unlock()
		if empty {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatal("close barrier entry was not released")
}

func TestRuntimeCloseBarrierTracksSessionOwnership(t *testing.T) {
	for _, testCase := range []struct {
		name       string
		sessionID  uint64
		wantDuring bool
	}{
		{name: "foreign session id is ignored", sessionID: 9, wantDuring: false},
		{name: "owned session without data is released", sessionID: 7, wantDuring: true},
	} {
		t.Run(testCase.name, func(t *testing.T) {
			conn := newScriptedConn(false)
			defer conn.Close()
			handler := &blockingCloseHandler{started: make(chan struct{}), release: make(chan struct{})}
			runtime := NewRuntimeWithProfile(conn, handler, frameclass.ClientFacingProfile, 0)
			runtime.SetSessionOwnershipLookup(func(sessionID uint64) bool { return sessionID == 7 })
			done := make(chan error, 1)
			go func() { done <- runtime.Run() }()

			conn.enqueueReadPayload(buildPayload(
				proto.OpSessionCloseNotice,
				proto.FlagNotice,
				testCase.sessionID,
				proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
			))
			select {
			case <-handler.started:
			case <-time.After(time.Second):
				t.Fatal("close handler did not start")
			}

			runtime.barrierMu.Lock()
			_, present := runtime.closeBarriers[testCase.sessionID]
			runtime.barrierMu.Unlock()
			if present != testCase.wantDuring {
				t.Fatalf("close barrier present = %v, want %v", present, testCase.wantDuring)
			}

			close(handler.release)
			if testCase.wantDuring {
				waitForCloseBarriersEmpty(t, runtime)
			}

			conn.Close()
			select {
			case <-done:
			case <-time.After(time.Second):
				t.Fatal("runtime did not stop after close ownership test")
			}
		})
	}
}
