package storer

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"time"

	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

const inboundHelloBootstrapTimeout = 5 * time.Second
const routeNoticeQueueCapacity = 32

var errRouteNoticeQueueFull = errors.New("gateway storer notice queue full")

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
		connection:        registry.AttachConnectionWithWriteTimeout(connectionID, conn, heartbeatTimeout),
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
	tlsRuntime *bootstrap.ServerTLSRuntime,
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

		go func(rawConn net.Conn) {
			defer rawConn.Close()
			bootstrapCtx, cancel := context.WithTimeout(ctx, inboundHelloBootstrapTimeout)
			defer cancel()
			conn := rawConn
			var err error
			if tlsRuntime != nil {
				conn, err = tlsRuntime.Accept(bootstrapCtx, rawConn)
			} else {
				err = bootstrap.AcceptClient(rawConn)
			}
			if err != nil {
				if !errors.Is(err, io.EOF) && !errors.Is(err, net.ErrClosed) {
					log.Printf("gateway storer bootstrap rejected from %s: %v", rawConn.RemoteAddr(), err)
				}
				return
			}
			runtime := newLinkRuntime(
				nextConnectionID(), conn, registry, gatewayToken,
				heartbeatInterval, heartbeatTimeout,
			)
			if err := runtime.Serve(ctx); err != nil && !errors.Is(err, net.ErrClosed) {
				log.Printf("gateway storer connection %d runtime: %v", runtime.connection.id, err)
			}
		}(conn)
	}
}

func (r *linkRuntime) Serve(ctx context.Context) error {
	defer r.registry.DisconnectConnection(r.connection.id)
	defer r.connection.conn.Close()

	log.Printf("gateway storer connection %d accepted from %s", r.connection.id, r.connection.conn.RemoteAddr())
	notices := make(chan routeNotice, routeNoticeQueueCapacity)
	noticeDone := make(chan struct{})
	go func() {
		r.runNoticeWorker(notices)
		close(noticeDone)
	}()

	done := make(chan error, 1)
	go func() {
		done <- r.serveFrames(notices)
	}()

	select {
	case <-ctx.Done():
		_ = r.connection.conn.Close()
		<-done
		close(notices)
		<-noticeDone
		return nil
	case err := <-done:
		close(notices)
		<-noticeDone
		if err != nil && !errors.Is(err, net.ErrClosed) {
			r.connection.writer.RecordDropDebug()
			log.Printf("drop-debug role=server side=gateway-storer connection=%d reason=%q snapshot=%+v", r.connection.id, err, r.connection.debugSnapshot())
		}
		return err
	}
}

type routeNotice struct {
	opCode     uint8
	upstreamID uint64
	body       []byte
}

func (r *linkRuntime) runNoticeWorker(notices <-chan routeNotice) {
	for notice := range notices {
		switch notice.opCode {
		case proto.OpSessionCloseNotice:
			r.registry.NotifyRouteSessionClosed(r.connection.id, notice.upstreamID, notice.body)
		case proto.OpSessionDataChangedNotice:
			r.registry.NotifyRouteSessionDataChanged(r.connection.id, notice.upstreamID)
		}
	}
}

func (r *linkRuntime) serveFrames(notices chan<- routeNotice) error {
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

		classified, err := transport.ClassifyFrame(payload, transport.GatewayStorerProfile)
		if err != nil {
			return err
		}
		frame := classified.Frame
		header := frame.Header
		if classified.ResponseStatus != 0 {
			if err := r.connection.writer.WriteResponsePayload(proto.BuildErrorResponse(
				header,
				classified.ResponseStatus,
			)); err != nil {
				return err
			}
			continue
		}

		if header.Flags&proto.FlagResponse == 0 {
			if header.Flags == proto.FlagNotice {
				if !registered {
					return fmt.Errorf("unexpected storer notice before register")
				}
				switch header.OpCode {
				case proto.OpSessionCloseNotice:
					if err := enqueueRouteNotice(notices, routeNotice{
						opCode:     proto.OpSessionCloseNotice,
						upstreamID: header.SessionID,
						body:       bytes.Clone(frame.Body),
					}); err != nil {
						return err
					}
					continue
				case proto.OpSessionDataChangedNotice:
					if err := enqueueRouteNotice(notices, routeNotice{
						opCode:     proto.OpSessionDataChangedNotice,
						upstreamID: header.SessionID,
					}); err != nil {
						return err
					}
					continue
				default:
					return fmt.Errorf("unsupported storer notice op: %d", header.OpCode)
				}
			}
			if registered {
				if err := r.connection.writer.WriteResponsePayload(
					proto.BuildErrorResponse(header, proto.StatusInvalidRequest),
				); err != nil {
					return err
				}
				continue
			}

			resp, accepted := r.registerGate.Handle(
				r.connection.id,
				r.connection.conn.RemoteAddr().String(),
				header,
				frame.Body,
			)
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
		r.connection.handleResponse(header, payload)
	}
}

func enqueueRouteNotice(notices chan<- routeNotice, notice routeNotice) error {
	select {
	case notices <- notice:
		return nil
	default:
		return errRouteNoticeQueueFull
	}
}
