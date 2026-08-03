package transport

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"yumedisk/server/internal/proto"
)

const networkTraceEnv = "YUMEDISK_NETWORK_TRACE_DIR"

type traceEvent struct {
	monoNS      int64
	kind        string
	frameID     uint64
	operationID uint64
	requestID   uint64
	sessionID   uint64
	opCode      uint8
	priority    uint8
	bytes       uint32
	offset      uint64
	length      uint32
	durationNS  int64
	result      uint8
}

type traceRing struct {
	events  []traceEvent
	head    int
	count   int
	dropped uint64
}

func newTraceRing(capacity int) traceRing {
	return traceRing{events: make([]traceEvent, capacity)}
}

func (r *traceRing) push(event traceEvent) bool {
	if r.count == len(r.events) {
		r.dropped++
		return false
	}
	index := (r.head + r.count) % len(r.events)
	r.events[index] = event
	r.count++
	return r.count == 1
}

func (r *traceRing) pop() (traceEvent, bool) {
	if r.count == 0 {
		return traceEvent{}, false
	}
	event := r.events[r.head]
	r.events[r.head] = traceEvent{}
	r.head = (r.head + 1) % len(r.events)
	r.count--
	return event, true
}

type traceState struct {
	mu             sync.Mutex
	ready          *sync.Cond
	control        traceRing
	data           traceRing
	closed         bool
	flushRequested uint64
	flushed        uint64
	written        uint64
	originWall     time.Time
	nextID         atomic.Uint64
}

type traceRecorder struct {
	state  *traceState
	joined chan struct{}
}

type TraceSnapshot struct {
	Enabled        bool
	ControlQueued  int
	DataQueued     int
	ControlDropped uint64
	DataDropped    uint64
	Written        uint64
}

func newTraceRecorder(component string) *traceRecorder {
	directory := os.Getenv(networkTraceEnv)
	if strings.TrimSpace(directory) == "" {
		return &traceRecorder{}
	}

	if err := os.MkdirAll(directory, 0o755); err != nil {
		log.Printf("network-trace disabled: %v", err)
		return &traceRecorder{}
	}
	origin := time.Now()
	name := fmt.Sprintf("network-trace-%s-%d-%d.log", sanitizeTraceComponent(component), os.Getpid(), origin.UnixNano())
	path := filepath.Join(directory, name)
	file, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		log.Printf("network-trace disabled: %v", err)
		return &traceRecorder{}
	}

	state := &traceState{
		control:    newTraceRing(512),
		data:       newTraceRing(2048),
		originWall: origin,
	}
	state.ready = sync.NewCond(&state.mu)
	state.nextID.Store(1)
	recorder := &traceRecorder{
		state:  state,
		joined: make(chan struct{}),
	}
	go runTraceWorker(state, file, recorder.joined)
	return recorder
}

func (t *traceRecorder) enabled() bool {
	return t != nil && t.state != nil
}

func (t *traceRecorder) nextFrameID() uint64 {
	if !t.enabled() {
		return 0
	}
	id := t.state.nextID.Add(1)
	if id == 0 {
		return t.state.nextID.Add(1)
	}
	return id
}

func (t *traceRecorder) record(event traceEvent, control bool) {
	if !t.enabled() {
		return
	}
	state := t.state
	state.mu.Lock()
	if state.closed {
		state.mu.Unlock()
		return
	}
	if event.monoNS == 0 {
		event.monoNS = time.Since(state.originWall).Nanoseconds()
	}
	wake := false
	if control {
		wake = state.control.push(event)
	} else {
		wake = state.data.push(event)
	}
	if wake {
		state.ready.Signal()
	}
	state.mu.Unlock()
}

func (t *traceRecorder) recordFrameQueued(payload []byte, frameID uint64, priority writePriority) {
	requestID, sessionID, opCode, offset, length := tracePayloadFields(payload)
	control := priority != priorityNormal
	if !control {
		control = opCode != proto.OpReadAt && opCode != proto.OpWriteAt
	}
	t.record(traceEvent{
		kind:      "frame_queue",
		frameID:   frameID,
		requestID: requestID,
		sessionID: sessionID,
		opCode:    opCode,
		priority:  uint8(priority),
		bytes:     uint32(len(payload)),
		offset:    offset,
		length:    length,
	}, control)
}

func (t *traceRecorder) recordFrame(kind string, payload []byte, frameID uint64, priority writePriority, duration time.Duration, result bool) {
	requestID, sessionID, opCode, offset, length := tracePayloadFields(payload)
	control := priority != priorityNormal || (opCode != proto.OpReadAt && opCode != proto.OpWriteAt)
	t.record(traceEvent{
		kind:       kind,
		frameID:    frameID,
		requestID:  requestID,
		sessionID:  sessionID,
		opCode:     opCode,
		priority:   uint8(priority),
		bytes:      uint32(len(payload)),
		offset:     offset,
		length:     length,
		durationNS: duration.Nanoseconds(),
		result:     boolByte(result),
	}, control)
}

func (t *traceRecorder) recordRequest(kind string, frame Frame, operationID uint64, duration time.Duration, result bool) {
	control := frame.Header.OpCode != proto.OpReadAt && frame.Header.OpCode != proto.OpWriteAt
	t.record(traceEvent{
		kind:        kind,
		requestID:   frame.Header.RequestID,
		sessionID:   frame.Header.SessionID,
		opCode:      frame.Header.OpCode,
		offset:      traceOffset(frame.Body),
		length:      traceLength(frame.Body),
		durationNS:  duration.Nanoseconds(),
		operationID: operationID,
		result:      boolByte(result),
	}, control)
}

func (t *traceRecorder) recordDropMarker() {
	t.record(traceEvent{kind: "drop_marker"}, true)
}

func (t *traceRecorder) snapshot() TraceSnapshot {
	if !t.enabled() {
		return TraceSnapshot{}
	}
	state := t.state
	state.mu.Lock()
	defer state.mu.Unlock()
	return TraceSnapshot{
		Enabled:        true,
		ControlQueued:  state.control.count,
		DataQueued:     state.data.count,
		ControlDropped: state.control.dropped,
		DataDropped:    state.data.dropped,
		Written:        state.written,
	}
}

func (t *traceRecorder) flushForDrop(timeout time.Duration) {
	if !t.enabled() {
		return
	}
	state := t.state
	deadline := time.Now().Add(timeout)
	state.mu.Lock()
	state.flushRequested++
	generation := state.flushRequested
	state.ready.Signal()
	timer := time.AfterFunc(timeout, func() {
		state.mu.Lock()
		state.ready.Broadcast()
		state.mu.Unlock()
	})
	for state.flushed < generation && !state.closed {
		remaining := time.Until(deadline)
		if remaining <= 0 {
			break
		}
		state.ready.Wait()
	}
	timer.Stop()
	state.mu.Unlock()
}

func (t *traceRecorder) close() {
	if !t.enabled() {
		return
	}
	state := t.state
	state.mu.Lock()
	if !state.closed {
		state.closed = true
		state.ready.Broadcast()
	}
	state.mu.Unlock()
	<-t.joined
}

func runTraceWorker(state *traceState, file *os.File, joined chan<- struct{}) {
	defer close(joined)
	defer file.Close()
	writer := bufio.NewWriterSize(file, 64*1024)
	fmt.Fprintf(writer, "# yumedisk-network-trace version=1 origin_wall_unix_ns=%d columns=mono_ns wall_unix_ns event frame_id operation_id request_id session_id opcode priority bytes offset length duration_ns result\n", state.originWall.UnixNano())
	writer.Flush()

	var batch [256]traceEvent
	for {
		count := 0
		state.mu.Lock()
		for state.control.count == 0 && state.data.count == 0 && !state.closed && state.flushed >= state.flushRequested {
			state.ready.Wait()
		}
		for count < len(batch) {
			event, ok := state.control.pop()
			if !ok {
				break
			}
			batch[count] = event
			count++
		}
		for count < len(batch) {
			event, ok := state.data.pop()
			if !ok {
				break
			}
			batch[count] = event
			count++
		}
		shouldExit := state.closed && state.control.count == 0 && state.data.count == 0
		state.mu.Unlock()

		for index := 0; index < count; index++ {
			event := batch[index]
			wallNS := state.originWall.UnixNano() + event.monoNS
			fmt.Fprintf(writer, "%d %d %s %d %d %d %d %d %d %d %d %d %d %d\n",
				event.monoNS, wallNS, event.kind, event.frameID, event.operationID,
				event.requestID, event.sessionID, event.opCode, event.priority,
				event.bytes, event.offset, event.length, event.durationNS, event.result)
		}
		if count > 0 {
			writer.Flush()
		}

		state.mu.Lock()
		state.written += uint64(count)
		if state.control.count == 0 && state.data.count == 0 && state.flushed < state.flushRequested {
			state.flushed = state.flushRequested
			state.ready.Broadcast()
		}
		state.mu.Unlock()
		if shouldExit {
			return
		}
	}
}

func tracePayloadFields(payload []byte) (uint64, uint64, uint8, uint64, uint32) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return 0, 0, 0, 0, 0
	}
	return header.RequestID, header.SessionID, header.OpCode, traceOffset(payload[proto.HeaderSize:]), traceLength(payload[proto.HeaderSize:])
}

func traceOffset(body []byte) uint64 {
	if len(body) < 8 {
		return 0
	}
	return binary.BigEndian.Uint64(body[:8])
}

func traceLength(body []byte) uint32 {
	if len(body) < 12 {
		return 0
	}
	return binary.BigEndian.Uint32(body[8:12])
}

func boolByte(value bool) uint8 {
	if value {
		return 1
	}
	return 0
}

func sanitizeTraceComponent(value string) string {
	var builder strings.Builder
	for _, char := range value {
		if (char >= 'a' && char <= 'z') || (char >= 'A' && char <= 'Z') || (char >= '0' && char <= '9') || char == '-' || char == '_' {
			builder.WriteRune(char)
		} else {
			builder.WriteByte('_')
		}
	}
	if builder.Len() == 0 {
		return "transport"
	}
	return builder.String()
}
