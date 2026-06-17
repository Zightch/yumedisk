package storer

import (
	"context"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/nettrace"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

const inboundHelloBootstrapTimeout = 5 * time.Second

type linkRuntime struct {
	registry          *Registry
	connection        *connection
	registerGate      *registerGate
	heartbeatInterval time.Duration
	heartbeatTimeout  time.Duration
}

func newLinkRuntime(
	connectionID uint64,
	conn net.Conn,
	registry *Registry,
	gatewayToken string,
	heartbeatInterval time.Duration,
	heartbeatTimeout time.Duration,
) *linkRuntime {
	return &linkRuntime{
		registry:          registry,
		connection:        registry.AttachConnection(connectionID, conn),
		registerGate:      newRegisterGate(registry.routes, gatewayToken),
		heartbeatInterval: heartbeatInterval,
		heartbeatTimeout:  heartbeatTimeout,
	}
}

func ServeListener(
	ctx context.Context,
	listener net.Listener,
	nextConnectionID func() uint64,
	registry *Registry,
	gatewayToken string,
	heartbeatInterval time.Duration,
	heartbeatTimeout time.Duration,
) error {
	if nextConnectionID == nil {
		return fmt.Errorf("storer listener requires connection id allocator")
	}
	if registry == nil {
		return fmt.Errorf("storer listener requires route registry")
	}

	for {
		conn, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			var netErr net.Error
			if errors.As(err, &netErr) && netErr.Temporary() {
				log.Printf("temporary storer accept error: %v", err)
				continue
			}
			return fmt.Errorf("accept storer connection: %w", err)
		}

		runtime := newLinkRuntime(
			nextConnectionID(),
			conn,
			registry,
			gatewayToken,
			heartbeatInterval,
			heartbeatTimeout,
		)
		go func() {
			if err := runtime.Serve(ctx); err != nil && !errors.Is(err, net.ErrClosed) {
				log.Printf("gateway storer connection %d runtime: %v", runtime.connection.id, err)
			}
		}()
	}
}

func (r *linkRuntime) Serve(ctx context.Context) error {
	defer r.registry.DisconnectConnection(r.connection.id)
	defer r.connection.conn.Close()

	if err := acceptHelloBootstrap(r.connection.conn); err != nil {
		if !errors.Is(err, io.EOF) && !errors.Is(err, net.ErrClosed) {
			log.Printf(
				"gateway storer connection %d bootstrap rejected from %s: %v",
				r.connection.id,
				r.connection.conn.RemoteAddr(),
				err,
			)
		}
		return nil
	}

	log.Printf("gateway storer connection %d accepted from %s", r.connection.id, r.connection.conn.RemoteAddr())
	done := make(chan error, 1)
	go func() {
		done <- r.serveFrames()
	}()

	select {
	case <-ctx.Done():
		_ = r.connection.conn.Close()
		<-done
		return nil
	case err := <-done:
		return err
	}
}

func (r *linkRuntime) serveFrames() error {
	buffer := make([]byte, transport.MaxPayloadSize)
	registered := false

	for {
		payload, err := transport.ReadFrameInto(r.connection.conn, buffer)
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}

		header, err := proto.ParseHeader(payload)
		if err != nil {
			return err
		}
		nettrace.ObservePayload("gateway storer link", "frame_received", r.connection.id, "", "inbound", payload)

		if header.Flags&proto.FlagResponse == 0 {
			if header.Flags == proto.FlagNotice {
				if !registered {
					return fmt.Errorf("unexpected storer notice before register")
				}
				nettrace.ObservePayload("gateway storer link", "handle_started", r.connection.id, "", "inbound", payload)
				if err := proto.ValidateNoticeHeader(header); err != nil {
					return err
				}
				switch header.OpCode {
				case proto.OpSessionCloseNotice:
					if _, err := proto.ParseSessionCloseNoticeBody(payload[proto.HeaderSize:]); err != nil {
						return err
					}
					r.registry.NotifyRouteSessionClosed(r.connection.id, header.SessionID, payload[proto.HeaderSize:])
					nettrace.ObservePayload("gateway storer link", "handle_finished", r.connection.id, "", "inbound", payload)
					continue
				case proto.OpSessionDataChangedNotice:
					if len(payload[proto.HeaderSize:]) != 0 {
						return fmt.Errorf("session data changed notice body must be empty")
					}
					r.registry.NotifyRouteSessionDataChanged(r.connection.id, header.SessionID)
					nettrace.ObservePayload("gateway storer link", "handle_finished", r.connection.id, "", "inbound", payload)
					continue
				default:
					return fmt.Errorf("unsupported storer notice op: %d", header.OpCode)
				}
			}
			if registered {
				nettrace.ObservePayload("gateway storer link", "handle_started", r.connection.id, "", "inbound", payload)
				response := proto.BuildErrorResponse(header, proto.StatusInvalidRequest)
				nettrace.ObservePayload("gateway storer link", "handle_finished", r.connection.id, "", "inbound", payload)
				nettrace.ObservePayload("gateway storer link", "response_generated", r.connection.id, "", "outbound", response)
				if err := r.connection.writer.WriteResponsePayload(
					response,
				); err != nil {
					return err
				}
				continue
			}

			nettrace.ObservePayload("gateway storer link", "handle_started", r.connection.id, "", "inbound", payload)
			resp, accepted := r.registerGate.Handle(
				r.connection.id,
				r.connection.conn.RemoteAddr().String(),
				header,
				payload[proto.HeaderSize:],
			)
			nettrace.ObservePayload("gateway storer link", "handle_finished", r.connection.id, "", "inbound", payload)
			nettrace.ObservePayload("gateway storer link", "response_generated", r.connection.id, "", "outbound", resp)
			if err := r.connection.writer.WriteResponsePayload(resp); err != nil {
				return err
			}
			if accepted {
				registered = true
				r.connection.markRegistered()
				r.connection.startHeartbeat(r.heartbeatInterval, r.heartbeatTimeout)
			}
			continue
		}

		if !registered {
			return fmt.Errorf("unexpected storer response before register")
		}
		nettrace.ObservePayload("gateway storer link", "handle_started", r.connection.id, "", "inbound", payload)
		r.connection.handleResponse(header, payload)
		nettrace.ObservePayload("gateway storer link", "handle_finished", r.connection.id, "", "inbound", payload)
	}
}

func acceptHelloBootstrap(conn net.Conn) error {
	if err := conn.SetDeadline(time.Now().Add(inboundHelloBootstrapTimeout)); err != nil {
		return fmt.Errorf("set hello bootstrap deadline: %w", err)
	}
	defer conn.SetDeadline(time.Time{})

	if err := bootstrap.AcceptClient(conn); err != nil {
		return fmt.Errorf("hello bootstrap failed: %w", err)
	}
	return nil
}
