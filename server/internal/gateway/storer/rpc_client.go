package storer

import (
	"bytes"
	"context"
	"errors"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/writer"
)

type rpcReply struct {
	header proto.Header
	body   []byte
}

type pendingRPC struct {
	header   proto.Header
	reply    chan rpcReply
	accept   func(uint64)
	openSent bool
}

type connection struct {
	id   uint64
	conn net.Conn

	writer *writer.PriorityWriter

	nextRequestID atomic.Uint64
	registered    atomic.Bool

	pendingMu sync.Mutex
	pending   map[uint64]pendingRPC
	closeOnce sync.Once
}

func newConnectionWithWriteTimeout(id uint64, conn net.Conn, writeTimeout time.Duration) *connection {
	connection := &connection{
		id:     id,
		conn:   conn,
		writer: writer.NewPriorityWriterWithWriteTimeout(conn, writeTimeout),

		pending: make(map[uint64]pendingRPC),
	}
	go connection.watchWriter()
	return connection
}

func (c *connection) watchWriter() {
	<-c.writer.Done()
	c.closePending()
}

// Only close notices travel from Gateway to Storer. The mapping removal
// already elected one sender. If its queue is exhausted, the link must
// release its sessions; silently dropping the notice strands an RW lease.
func (c *connection) sendClose(sessionID uint64, body []byte) error {
	payload := proto.BuildNotice(proto.OpSessionCloseNotice, sessionID, body)
	err := c.writer.TryWriteUrgentControl(payload)
	if err != nil {
		c.closePending()
	}
	return err
}

type rpcOptions struct {
	heartbeatTimeout time.Duration
	enqueued         func()
	accept           func(uint64)
}

func (c *connection) roundTrip(ctx context.Context, op uint8, sessionID uint64, body []byte, opts rpcOptions) (rpcReply, error) {
	header := proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          op,
		RequestID:       c.nextNonZeroRequestID(),
		SessionID:       sessionID,
	}
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(header, payload)
	copy(payload[proto.HeaderSize:], body)

	respCh := make(chan rpcReply, 1)
	c.pendingMu.Lock()
	c.pending[header.RequestID] = pendingRPC{header: header, reply: respCh, accept: opts.accept}
	c.pendingMu.Unlock()

	var beforeWrite func() bool
	if header.OpCode == proto.OpSessionOpen {
		beforeWrite = func() bool { return c.selectOpen(ctx, header.RequestID) }
	}
	err := c.writer.Take(ctx, payload, beforeWrite)
	if opts.enqueued != nil {
		opts.enqueued()
	}
	if err != nil {
		c.removePending(header.RequestID)
		return rpcReply{}, err
	}

	var timeoutCh <-chan time.Time
	if timeout := opts.heartbeatTimeout; op == proto.OpLinkHeartbeat && timeout > 0 {
		timer := time.NewTimer(timeout)
		defer timer.Stop()
		timeoutCh = timer.C
	}

	select {
	case resp, ok := <-respCh:
		if !ok {
			return rpcReply{}, errors.New("storer connection closed")
		}
		return resp, nil
	case <-ctx.Done():
		if header.OpCode != proto.OpSessionOpen {
			c.removePending(header.RequestID)
		} else if !c.cancelOpen(header.RequestID) {
			// The receive loop already transferred ownership (or closed
			// the reply). The caller now owns rollback, never both sides.
			if resp, ok := <-respCh; ok {
				return resp, nil
			}
		}
		return rpcReply{}, ctx.Err()
	case <-timeoutCh:
		c.removePending(header.RequestID)
		return rpcReply{}, errors.New("storer heartbeat timeout")
	}
}

func (c *connection) removePending(requestID uint64) {
	c.pendingMu.Lock()
	delete(c.pending, requestID)
	c.pendingMu.Unlock()
}

// The writer, cancellation and receive loop arbitrate Open under pendingMu.
// Until selection, cancellation can retract it without a late response.
func (c *connection) selectOpen(ctx context.Context, id uint64) bool {
	c.pendingMu.Lock()
	defer c.pendingMu.Unlock()
	p, ok := c.pending[id]
	if !ok || ctx.Err() != nil {
		return false
	}
	p.openSent = true
	c.pending[id] = p
	return true
}

func (c *connection) cancelOpen(id uint64) bool {
	c.pendingMu.Lock()
	defer c.pendingMu.Unlock()
	p, ok := c.pending[id]
	if !ok {
		return false
	}
	if !p.openSent {
		delete(c.pending, id)
	} else {
		// Keep only the obligation to close a late successful Open.
		p.accept = nil
		c.pending[id] = p
	}
	return true
}

// Check wire order on the receive loop, before waking any waiting worker.
// A nonzero return identifies the single session to close.
func (c *connection) handleResponse(header proto.Header, body []byte) uint64 {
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
	// Only Open may assign a different session identifier in the reply.
	if header.OpCode != p.header.OpCode || (header.OpCode != proto.OpSessionOpen && header.SessionID != id) {
		if id != 0 {
			c.pendingMu.Unlock()
			return id
		}
		delete(c.pending, header.RequestID)
		close(p.reply)
		c.pendingMu.Unlock()
		return 0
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
	if p.header.OpCode == proto.OpSessionOpen {
		late := p.finishOpen(header)
		c.pendingMu.Unlock()
		if late {
			_ = c.sendClose(header.SessionID, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose))
		}
		return 0
	}
	c.pendingMu.Unlock()
	p.reply <- rpcReply{header: header, body: bytes.Clone(body)}
	return 0
}

// Called under pendingMu. Open has no response body. Publish the mapping
// and buffered reply together, or tell the caller to close a late success
// after unlocking. Never enqueue a frame while holding pendingMu.
func (p pendingRPC) finishOpen(h proto.Header) (needsClose bool) {
	if !p.openSent {
		close(p.reply)
		return false
	}
	if h.StatusCode == proto.StatusOK && h.SessionID != 0 {
		if p.accept == nil {
			return true
		}
		p.accept(h.SessionID)
	}
	p.reply <- rpcReply{header: h}
	return false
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
				nonce++
				if nonce == 0 {
					nonce++
				}
				body := proto.BuildLinkHeartbeatBody(nonce)
				resp, err := c.roundTrip(context.Background(), proto.OpLinkHeartbeat, 0, body, rpcOptions{heartbeatTimeout: timeout})
				if err != nil || resp.header.StatusCode != proto.StatusOK || !bytes.Equal(resp.body, body) {
					_ = c.conn.Close()
					return
				}
			case <-c.writer.Done():
				return
			}
		}
	}()
}
