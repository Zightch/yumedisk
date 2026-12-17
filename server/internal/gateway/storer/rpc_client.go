package storer

import (
	"context"
	"errors"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/gateway/routeapi"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/writer"
)

type pendingRPC struct {
	header proto.Header
	reply  chan []byte
}

type connection struct {
	id   uint64
	conn net.Conn

	writer     *writer.PriorityWriter
	noticeGate *writer.NoticeGate

	nextRequestID atomic.Uint64
	registered    atomic.Bool

	pendingMu sync.Mutex
	pending   map[uint64]pendingRPC
	closeOnce sync.Once

	heartbeatStop chan struct{}
	heartbeatOnce sync.Once
}

func newConnectionWithWriteTimeout(id uint64, conn net.Conn, writeTimeout time.Duration) *connection {
	connection := &connection{
		id:            id,
		conn:          conn,
		writer:        writer.NewPriorityWriterWithWriteTimeout(conn, writeTimeout),
		noticeGate:    writer.NewNoticeGate(),
		pending:       make(map[uint64]pendingRPC),
		heartbeatStop: make(chan struct{}),
	}
	go connection.watchWriter()
	return connection
}

func (c *connection) watchWriter() {
	<-c.writer.Done()
	c.closePending()
}

func (c *connection) roundTrip(payload []byte) ([]byte, error) {
	return c.roundTripWithContext(context.Background(), payload)
}

func (c *connection) notify(payload []byte) error {
	return c.writer.WritePayload(payload)
}

func (c *connection) sendUrgentControl(payload []byte) error {
	return c.writer.WriteUrgentControl(payload)
}

func (c *connection) sendNotice(sessionID uint64, opCode uint8, body []byte) error {
	key := writer.NoticeKey{ConnectionID: c.id, SessionID: sessionID}
	switch opCode {
	case proto.OpSessionDataChangedNotice:
		payload := proto.BuildNotice(opCode, sessionID, body)
		return c.noticeGate.SendDataChanged(key, func() error {
			return c.writer.TryWritePayload(payload)
		})
	case proto.OpSessionCloseNotice:
		payload := proto.BuildNotice(opCode, sessionID, body)
		dataChanged := proto.BuildNotice(proto.OpSessionDataChangedNotice, sessionID, nil)
		return c.noticeGate.SendClosed(key, func() error {
			c.writer.DropQueuedNormalPayload(dataChanged)
			return c.writer.TryWriteUrgentControl(payload)
		})
	default:
		return c.notify(proto.BuildNotice(opCode, sessionID, body))
	}
}

func (c *connection) roundTripUrgentControl(payload []byte) ([]byte, error) {
	return c.roundTripUrgentControlWithContext(context.Background(), payload)
}

func (c *connection) roundTripUrgentControlWithTimeout(payload []byte, timeout time.Duration) ([]byte, error) {
	return c.roundTripWithPriorityContext(context.Background(), payload, timeout, true)
}

func (c *connection) roundTripWithContext(ctx context.Context, payload []byte) ([]byte, error) {
	return c.roundTripWithPriorityContext(ctx, payload, 0, false)
}

func (c *connection) roundTripUrgentControlWithContext(ctx context.Context, payload []byte) ([]byte, error) {
	return c.roundTripWithPriorityContext(ctx, payload, 0, true)
}

func (c *connection) roundTripWithPriorityContext(ctx context.Context, payload []byte, timeout time.Duration, urgent bool) ([]byte, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return nil, err
	}
	if urgent {
		if err := writer.ValidateUrgentControlPayload(payload); err != nil {
			return nil, err
		}
	}
	header.RequestID = c.nextNonZeroRequestID()
	proto.EncodeHeader(header, payload)

	respCh := make(chan []byte, 1)
	c.pendingMu.Lock()
	c.pending[header.RequestID] = pendingRPC{header, respCh}
	c.pendingMu.Unlock()

	if urgent {
		err = c.writer.WriteUrgentControlContext(ctx, payload)
	} else {
		err = c.writer.WritePayloadContext(ctx, payload)
	}
	// The gateway pause barrier counts pre-pause data requests until they are
	// behind this writer. Report the enqueue attempt even on failure so the
	// barrier cannot hang when the link is going away.
	routeapi.NotifyRequestEnqueued(ctx)
	if err != nil {
		c.pendingMu.Lock()
		delete(c.pending, header.RequestID)
		c.pendingMu.Unlock()
		return nil, err
	}

	var timer *time.Timer
	var timeoutCh <-chan time.Time
	if timeout > 0 {
		timer = time.NewTimer(timeout)
		defer timer.Stop()
		timeoutCh = timer.C
	}

	select {
	case resp, ok := <-respCh:
		if !ok {
			return nil, errors.New("storer connection closed")
		}
		return resp, nil
	case <-ctx.Done():
		c.removePending(header.RequestID)
		return nil, ctx.Err()
	case <-timeoutCh:
		c.removePending(header.RequestID)
		return nil, errors.New("storer heartbeat timeout")
	}
}

func (c *connection) removePending(requestID uint64) {
	c.pendingMu.Lock()
	delete(c.pending, requestID)
	c.pendingMu.Unlock()
}

// Check wire order on the receive loop, before waking any waiting worker.
// A nonzero return identifies the single session to close.
func (c *connection) handleResponse(header proto.Header, payload []byte) uint64 {
	c.pendingMu.Lock()
	p, ok := c.pending[header.RequestID]
	if !ok {
		c.pendingMu.Unlock()
		if header.OpCode == proto.OpReadAt || header.OpCode == proto.OpWriteAt {
			return header.SessionID
		}
		return 0
	}
	id := p.header.SessionID
	if id != 0 && (header.OpCode != p.header.OpCode || id != header.SessionID) {
		c.pendingMu.Unlock()
		return id
	}
	if header.OpCode == proto.OpSessionPause && header.StatusCode == proto.StatusOK {
		for _, q := range c.pending {
			if q.header.SessionID == id && (q.header.OpCode == proto.OpReadAt || q.header.OpCode == proto.OpWriteAt) {
				c.pendingMu.Unlock()
				return id
			}
		}
	}
	delete(c.pending, header.RequestID)
	c.pendingMu.Unlock()
	p.reply <- append([]byte(nil), payload...)
	return 0
}

func (c *connection) cancelSession(id uint64) {
	c.pendingMu.Lock()
	defer c.pendingMu.Unlock()
	for k, p := range c.pending {
		if p.header.SessionID == id {
			delete(c.pending, k)
			close(p.reply)
		}
	}
}

func (c *connection) closePending() {
	c.closeOnce.Do(func() {
		c.stopHeartbeat()
		c.writer.Close()
		c.pendingMu.Lock()
		for id, ch := range c.pending {
			delete(c.pending, id)
			close(ch.reply)
		}
		c.pendingMu.Unlock()
	})
}

func (c *connection) nextNonZeroRequestID() uint64 {
	id := c.nextRequestID.Add(1)
	if id == 0 {
		id = c.nextRequestID.Add(1)
	}
	return id
}

func (c *connection) startHeartbeat(interval time.Duration, timeout time.Duration) {
	go func() {
		ticker := time.NewTicker(interval)
		defer ticker.Stop()
		var nonce uint64
		for {
			select {
			case <-ticker.C:
				if !c.registered.Load() {
					continue
				}
				nonce++
				if nonce == 0 {
					nonce++
				}
				payload := make([]byte, proto.HeaderSize+proto.LinkHeartbeatBodySize)
				proto.EncodeHeader(proto.Header{
					ProtocolVersion: proto.ProtocolVersion,
					HeaderLen:       proto.HeaderSize,
					OpCode:          proto.OpLinkHeartbeat,
					RequestID:       1,
				}, payload)
				copy(payload[proto.HeaderSize:], proto.BuildLinkHeartbeatBody(nonce))
				if _, err := c.roundTripUrgentControlWithTimeout(payload, timeout); err != nil {
					_ = c.conn.Close()
					return
				}
			case <-c.heartbeatStop:
				return
			}
		}
	}()
}

func (c *connection) stopHeartbeat() {
	c.heartbeatOnce.Do(func() {
		close(c.heartbeatStop)
	})
}
