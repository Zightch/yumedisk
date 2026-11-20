package client

import (
	"net"
	"testing"
	"time"

	clientauth "yumedisk/server/internal/gateway/client/auth"
	clientsession "yumedisk/server/internal/gateway/client/session"
	"yumedisk/server/internal/proto"
)

func TestClientHeartbeatWatchdogTimesOutWithoutHeartbeat(t *testing.T) {
	t.Parallel()

	serverConn, clientConn := net.Pipe()
	defer serverConn.Close()
	defer clientConn.Close()

	watchdog := newClientHeartbeatWatchdog(100 * time.Millisecond)
	watchdog.Mark()
	errCh := watchdog.Start(serverConn)
	defer watchdog.Stop()

	select {
	case err := <-errCh:
		if err != errConnHeartbeatTimeout {
			t.Fatalf("unexpected watchdog error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("watchdog did not time out")
	}
}

func TestConnHeartbeatMarksClientWatchdog(t *testing.T) {
	t.Parallel()

	handler := &Handler{
		sessionOpener: clientsession.NewOpener(nil, nil, clientauth.NewRegistry()),
		grants:        clientauth.NewRegistry(),
		notices:       NewNoticeRuntime("test"),
	}
	state := handler.NewConnectionState(17)
	watchdog := newClientHeartbeatWatchdog(time.Second)
	state.SetHeartbeatMarker(watchdog)

	resp, err := handleClassifiedFrame(t, handler, state, buildRequest(proto.OpConnHeartbeat, 1, 0, nil))
	if err != nil {
		t.Fatalf("handle heartbeat: %v", err)
	}
	if header := mustParseGatewayHeader(t, resp); header.StatusCode != proto.StatusOK {
		t.Fatalf("unexpected heartbeat status: %d", header.StatusCode)
	}
	if watchdog.deadlineUnixNano.Load() == 0 {
		t.Fatal("expected watchdog mark to be updated")
	}
}
