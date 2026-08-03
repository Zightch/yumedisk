package connection

import (
	"context"
	"errors"
	"io"
	"log"
	"net"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

var ErrProtocolViolation = errors.New("protocol violation")

type Parent interface {
	HandlePayload(state *State, payload []byte) ([]byte, error)
	CloseConnectionWithReason(connectionID uint64, reason uint16)
}

type ContextParent interface {
	HandlePayloadContext(ctx context.Context, state *State, payload []byte) ([]byte, error)
}

type FrameParent interface {
	HandleFrame(state *State, frame transport.Frame) ([]byte, error)
}

type ContextFrameParent interface {
	HandleFrameContext(ctx context.Context, state *State, frame transport.Frame) ([]byte, error)
}

type Watchdog interface {
	HeartbeatMarker
	Start(conn net.Conn) <-chan error
	Stop()
}

type debugWatchdog interface {
	DebugSnapshot() any
}

type Handler struct {
	parent Parent
	state  *State
}

type Hooks struct {
	LogPrefix       string
	WriteTimeout    time.Duration
	OnConnected     func(conn net.Conn, state *State)
	OnRuntimeReady  func(runtime *transport.Runtime, state *State)
	OnClosed        func(state *State)
	WatchdogFactory func() Watchdog
	TLSRuntime      *bootstrap.ServerTLSRuntime
}

func NewHandler(parent Parent, state *State) *Handler {
	return &Handler{
		parent: parent,
		state:  state,
	}
}

func (h *Handler) HandlePayload(payload []byte) ([]byte, error) {
	return h.parent.HandlePayload(h.state, payload)
}

func (h *Handler) HandleFrame(frame transport.Frame) ([]byte, error) {
	if parent, ok := h.parent.(FrameParent); ok {
		return parent.HandleFrame(h.state, frame)
	}
	return h.parent.HandlePayload(h.state, frame.Payload)
}

func (h *Handler) HandlePayloadContext(ctx context.Context, payload []byte) ([]byte, error) {
	if parent, ok := h.parent.(ContextParent); ok {
		return parent.HandlePayloadContext(ctx, h.state, payload)
	}
	return h.parent.HandlePayload(h.state, payload)
}

func (h *Handler) HandleFrameContext(ctx context.Context, frame transport.Frame) ([]byte, error) {
	if parent, ok := h.parent.(ContextFrameParent); ok {
		return parent.HandleFrameContext(ctx, h.state, frame)
	}
	if parent, ok := h.parent.(FrameParent); ok {
		return parent.HandleFrame(h.state, frame)
	}
	return h.parent.HandlePayload(h.state, frame.Payload)
}

func ServeAcceptedConnection(
	ctx context.Context,
	conn net.Conn,
	handler Parent,
	connectionID uint64,
	hooks Hooks,
) {
	logPrefix := hooks.LogPrefix
	if logPrefix == "" {
		logPrefix = "client"
	}

	defer conn.Close()
	activeConn := net.Conn(conn)
	var bootstrapErr error
	if hooks.TLSRuntime != nil {
		activeConn, bootstrapErr = hooks.TLSRuntime.Accept(ctx, conn)
	} else {
		bootstrapErr = bootstrap.AcceptClient(conn)
	}
	if bootstrapErr != nil {
		if !errors.Is(bootstrapErr, io.EOF) && !errors.Is(bootstrapErr, net.ErrClosed) {
			log.Printf("%s bootstrap rejected from %s: %v", logPrefix, conn.RemoteAddr(), bootstrapErr)
		}
		return
	}
	conn = activeConn

	state := &State{ID: connectionID}
	if hooks.OnConnected != nil {
		hooks.OnConnected(conn, state)
	}

	var watchdog Watchdog
	var watchdogErr <-chan error
	if hooks.WatchdogFactory != nil {
		watchdog = hooks.WatchdogFactory()
		state.SetHeartbeatMarker(watchdog)
		watchdog.Mark()
		watchdogErr = watchdog.Start(conn)
		defer watchdog.Stop()
	}

	closeReason := proto.SessionCloseReasonNormalClose
	defer func() {
		state.Close()
		handler.CloseConnectionWithReason(state.ID, closeReason)
	}()
	if hooks.OnClosed != nil {
		defer hooks.OnClosed(state)
	}

	log.Printf("%s connection %d accepted from %s", logPrefix, state.ID, conn.RemoteAddr())

	// The transport runtime owns packet framing for this TCP connection; the
	// higher-level connection state and business protocol run on top of it.
	runtime := transport.NewRuntimeWithProfile(
		conn,
		NewHandler(handler, state),
		transport.ClientFacingProfile,
		hooks.WriteTimeout,
	)
	if hooks.OnRuntimeReady != nil {
		hooks.OnRuntimeReady(runtime, state)
	}
	done := make(chan error, 1)
	go func() {
		done <- runtime.Run()
	}()

	select {
	case <-ctx.Done():
		closeReason = proto.SessionCloseReasonGatewayShutdown
		_ = runtime.Close()
		<-done
	case err := <-watchdogErr:
		if err != nil && !errors.Is(err, net.ErrClosed) {
			runtime.RecordDropDebug()
			log.Printf("drop-debug role=server side=client connection=%d reason=%q watchdog=%+v runtime=%+v", state.ID, err, watchdogSnapshot(watchdog), runtime.DebugSnapshot())
		}
		_ = runtime.Close()
		<-done
		if err != nil && !errors.Is(err, net.ErrClosed) {
			log.Printf("%s connection %d heartbeat timeout: %v", logPrefix, state.ID, err)
		}
	case err := <-done:
		if isProtocolViolation(err) {
			closeReason = proto.SessionCloseReasonProtocolError
		}
		if err != nil && !errors.Is(err, net.ErrClosed) {
			runtime.RecordDropDebug()
			log.Printf("drop-debug role=server side=client connection=%d reason=%q runtime=%+v", state.ID, err, runtime.DebugSnapshot())
			log.Printf("%s connection %d runtime: %v", logPrefix, state.ID, err)
		}
	}
}

func watchdogSnapshot(watchdog Watchdog) any {
	if debug, ok := watchdog.(debugWatchdog); ok {
		return debug.DebugSnapshot()
	}
	return "unavailable"
}

func isProtocolViolation(err error) bool {
	return errors.Is(err, ErrProtocolViolation) ||
		errors.Is(err, transport.ErrProtocolFrame) ||
		errors.Is(err, transport.ErrPayloadOutOfRange) ||
		errors.Is(err, transport.ErrBufferTooSmall) ||
		errors.Is(err, proto.ErrPayloadTooSmall)
}
