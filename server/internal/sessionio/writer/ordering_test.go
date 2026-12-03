package writer

import (
	"testing"
	"time"

	"yumedisk/server/internal/proto"
)

func TestValidateUrgentControlPayloadAcceptsConfiguredControlFrames(t *testing.T) {
	t.Parallel()

	allowed := [][]byte{
		buildPayload(proto.OpAuthStart, 0, 0, nil),
		buildPayload(proto.OpAuthStart, proto.FlagResponse, 0, nil),
		buildPayload(proto.OpSessionOpen, 0, 0, nil),
		buildPayload(proto.OpSessionDescribe, proto.FlagResponse, 7, nil),
		buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil),
		buildPayload(proto.OpLinkHeartbeat, proto.FlagResponse, 0, proto.BuildLinkHeartbeatBody(9)),
		buildPayload(proto.OpSessionCloseNotice, proto.FlagNotice, 7, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose)),
		buildPayload(proto.OpStorerRegister, proto.FlagResponse, 0, nil),
	}
	for _, payload := range allowed {
		if err := ValidateUrgentControlPayload(payload); err != nil {
			t.Fatalf("expected control payload to pass gate: %v", err)
		}
	}

	disallowed := [][]byte{
		buildPayload(proto.OpReadAt, 0, 7, []byte{1, 2, 3}),
		buildPayload(proto.OpWriteAt, 0, 7, []byte{1, 2, 3}),
		buildPayload(proto.OpSessionDataChangedNotice, proto.FlagNotice, 7, nil),
	}
	for _, payload := range disallowed {
		if err := ValidateUrgentControlPayload(payload); err == nil {
			t.Fatal("expected business payload to fail urgent gate")
		}
	}
}

func TestPriorityWriterPrioritizesUrgentAfterCurrentFrame(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	doneCh := make(chan error, 3)
	go func() { doneCh <- writer.WritePayload([]byte("normal-one")) }()
	conn.waitFirstFrameStarted(t)
	go func() { doneCh <- writer.WritePayload([]byte("normal-two")) }()
	go func() {
		doneCh <- writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, proto.FlagResponse, 0, nil))
	}()
	time.Sleep(10 * time.Millisecond)
	conn.releaseFirstFrame()

	first := conn.readWrittenPayload(t)
	if string(first) != "normal-one" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}

	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse urgent frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat || secondHeader.Flags != proto.FlagResponse {
		t.Fatalf("unexpected urgent frame header: %+v", secondHeader)
	}

	third := conn.readWrittenPayload(t)
	if string(third) != "normal-two" {
		t.Fatalf("unexpected third frame: %q", string(third))
	}

	for i := 0; i < 3; i++ {
		if err := <-doneCh; err != nil {
			t.Fatalf("write %d failed: %v", i, err)
		}
	}
}

func TestPriorityWriterKeepsHeartbeatSlotWhenUrgentQueueIsFull(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("normal-one")); err != nil {
		t.Fatalf("enqueue first normal frame: %v", err)
	}
	conn.waitFirstFrameStarted(t)

	for index := 0; index < urgentQueueCapacity; index++ {
		if err := writer.WriteUrgentControl(buildPayload(proto.OpAuthStart, 0, 0, nil)); err != nil {
			t.Fatalf("enqueue urgent frame %d: %v", index, err)
		}
	}

	heartbeatDone := make(chan error, 1)
	go func() {
		heartbeatDone <- writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	}()
	select {
	case err := <-heartbeatDone:
		if err != nil {
			t.Fatalf("enqueue heartbeat: %v", err)
		}
	case <-time.After(200 * time.Millisecond):
		conn.Close()
		t.Fatal("heartbeat enqueue was blocked by a full urgent queue")
	}

	conn.releaseFirstFrame()
	if first := conn.readWrittenPayload(t); string(first) != "normal-one" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}
	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse heartbeat frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat {
		t.Fatalf("heartbeat did not precede queued urgent controls: %+v", secondHeader)
	}
}

func TestPriorityWriterKeepsHeartbeatProgressWhenNormalQueueIsFull(t *testing.T) {
	t.Parallel()

	conn := newScriptedConn(true)
	defer conn.Close()

	writer := NewPriorityWriter(conn)
	defer writer.Close()

	if err := writer.WritePayload([]byte("normal-current")); err != nil {
		t.Fatalf("enqueue current normal frame: %v", err)
	}
	conn.waitFirstFrameStarted(t)
	for index := 0; index < normalQueueCapacity; index++ {
		if err := writer.WritePayload([]byte("normal-queued")); err != nil {
			t.Fatalf("enqueue normal frame %d: %v", index, err)
		}
	}

	heartbeatDone := make(chan error, 1)
	go func() {
		heartbeatDone <- writer.WriteUrgentControl(buildPayload(proto.OpConnHeartbeat, 0, 0, nil))
	}()
	select {
	case err := <-heartbeatDone:
		if err != nil {
			t.Fatalf("enqueue heartbeat: %v", err)
		}
	case <-time.After(200 * time.Millisecond):
		conn.Close()
		t.Fatal("heartbeat enqueue was blocked by a full normal queue")
	}

	conn.releaseFirstFrame()
	if first := conn.readWrittenPayload(t); string(first) != "normal-current" {
		t.Fatalf("unexpected first frame: %q", string(first))
	}
	second := conn.readWrittenPayload(t)
	secondHeader, err := proto.ParseHeader(second)
	if err != nil {
		t.Fatalf("parse heartbeat frame: %v", err)
	}
	if secondHeader.OpCode != proto.OpConnHeartbeat {
		t.Fatalf("heartbeat did not precede queued normal frames: %+v", secondHeader)
	}
}
