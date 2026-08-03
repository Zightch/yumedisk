package storer

import (
	"context"
	"encoding/binary"
	"errors"
	"log"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

type connection struct {
	id   uint64
	conn net.Conn

	writer     *transport.PriorityWriter
	noticeGate *transport.NoticeGate

	nextRequestID atomic.Uint64
	registered    atomic.Bool

	pendingMu   sync.Mutex
	pending     map[uint64]chan []byte
	pendingMeta map[uint64]pendingDebugInfo
	closeOnce   sync.Once

	heartbeatStop chan struct{}
	heartbeatOnce sync.Once
}

type pendingDebugInfo struct {
	opCode     uint8
	sessionID  uint64
	offset     uint64
	length     uint32
	enqueuedAt time.Time
}

func newConnection(id uint64, conn net.Conn) *connection {
	return newConnectionWithWriteTimeout(id, conn, 0)
}

func newConnectionWithWriteTimeout(id uint64, conn net.Conn, writeTimeout time.Duration) *connection {
	connection := &connection{
		id:            id,
		conn:          conn,
		writer:        transport.NewPriorityWriterWithWriteTimeout(conn, writeTimeout),
		noticeGate:    transport.NewNoticeGate(),
		pending:       make(map[uint64]chan []byte),
		pendingMeta:   make(map[uint64]pendingDebugInfo),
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
	key := transport.NoticeKey{ConnectionID: c.id, SessionID: sessionID}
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

func (c *connection) roundTripWithTimeout(payload []byte, timeout time.Duration) ([]byte, error) {
	return c.roundTripWithPriorityContext(context.Background(), payload, timeout, false)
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
		if err := transport.ValidateUrgentControlPayload(payload); err != nil {
			return nil, err
		}
	}
	header.RequestID = c.nextNonZeroRequestID()
	proto.EncodeHeader(header, payload)

	respCh := make(chan []byte, 1)
	c.pendingMu.Lock()
	c.pending[header.RequestID] = respCh
	c.pendingMeta[header.RequestID] = pendingDebugInfo{
		opCode:     header.OpCode,
		sessionID:  header.SessionID,
		offset:     payloadOffset(header.OpCode, payload),
		length:     payloadLength(header.OpCode, payload),
		enqueuedAt: time.Now(),
	}
	c.pendingMu.Unlock()

	if urgent {
		err = c.writer.WriteUrgentControlContext(ctx, payload)
	} else {
		err = c.writer.WritePayloadContext(ctx, payload)
	}
	if err != nil {
		c.pendingMu.Lock()
		delete(c.pending, header.RequestID)
		delete(c.pendingMeta, header.RequestID)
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
	delete(c.pendingMeta, requestID)
	c.pendingMu.Unlock()
}

func (c *connection) handleResponse(header proto.Header, payload []byte) {
	resp := make([]byte, len(payload))
	copy(resp, payload)

	c.pendingMu.Lock()
	ch := c.pending[header.RequestID]
	delete(c.pending, header.RequestID)
	delete(c.pendingMeta, header.RequestID)
	c.pendingMu.Unlock()
	if ch != nil {
		ch <- resp
		close(ch)
	}
}

func (c *connection) markRegistered() {
	c.registered.Store(true)
}

func (c *connection) closePending() {
	c.closeOnce.Do(func() {
		c.stopHeartbeat()
		c.writer.Close()
		c.pendingMu.Lock()
		for id, ch := range c.pending {
			delete(c.pending, id)
			delete(c.pendingMeta, id)
			close(ch)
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
					c.writer.RecordDropDebug()
					log.Printf("drop-debug role=server side=gateway-storer connection=%d reason=%q snapshot=%+v", c.id, err, c.debugSnapshot())
					_ = c.conn.Close()
					return
				}
			case <-c.heartbeatStop:
				return
			}
		}
	}()
}

type connectionDebugSnapshot struct {
	ConnectionID     uint64
	PendingRequests  int
	OldestPendingAge time.Duration
	OldestOpCode     uint8
	OldestRequestID  uint64
	OldestSessionID  uint64
	OldestOffset     uint64
	OldestLength     uint32
	Writer           transport.PriorityWriterDebugSnapshot
	Registered       bool
}

func (c *connection) debugSnapshot() connectionDebugSnapshot {
	now := time.Now()
	c.pendingMu.Lock()
	oldest := time.Time{}
	var oldestInfo pendingDebugInfo
	var oldestRequestID uint64
	for requestID, info := range c.pendingMeta {
		if oldest.IsZero() || info.enqueuedAt.Before(oldest) {
			oldest = info.enqueuedAt
			oldestInfo = info
			oldestRequestID = requestID
		}
	}
	snapshot := connectionDebugSnapshot{
		ConnectionID:    c.id,
		PendingRequests: len(c.pending),
		Registered:      c.registered.Load(),
		OldestOpCode:    oldestInfo.opCode,
		OldestRequestID: oldestRequestID,
		OldestSessionID: oldestInfo.sessionID,
		OldestOffset:    oldestInfo.offset,
		OldestLength:    oldestInfo.length,
		Writer:          c.writer.DebugSnapshot(),
	}
	c.pendingMu.Unlock()
	if !oldest.IsZero() {
		snapshot.OldestPendingAge = now.Sub(oldest)
	}
	return snapshot
}

func payloadOffset(opCode uint8, payload []byte) uint64 {
	if (opCode != proto.OpReadAt && opCode != proto.OpWriteAt) || len(payload) < proto.HeaderSize+8 {
		return 0
	}
	return binary.BigEndian.Uint64(payload[proto.HeaderSize : proto.HeaderSize+8])
}

func payloadLength(opCode uint8, payload []byte) uint32 {
	if (opCode != proto.OpReadAt && opCode != proto.OpWriteAt) || len(payload) < proto.HeaderSize+12 {
		return 0
	}
	return binary.BigEndian.Uint32(payload[proto.HeaderSize+8 : proto.HeaderSize+12])
}

func (c *connection) stopHeartbeat() {
	c.heartbeatOnce.Do(func() {
		close(c.heartbeatStop)
	})
}
