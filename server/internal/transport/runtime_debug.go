package transport

import (
	"encoding/binary"
	"sync"
	"sync/atomic"
	"time"
)

type runtimeDebugState struct {
	mu sync.Mutex

	readerPhase   string
	readerPhaseAt time.Time

	heartbeatQueueLen int
	lifecycleQueueLen int
	dataIngressLen    int
	dataIngressCap    int
	dataSlotsUsed     int
	dataSlotsCap      int

	currentControl *controlDebugTask
	nextTaskID     atomic.Uint64
	dataTasks      map[uint64]*dataDebugTask
}

type controlDebugTask struct {
	opCode    uint8
	requestID uint64
	startedAt time.Time
}

type dataDebugTask struct {
	opCode    uint8
	requestID uint64
	offset    uint64
	length    uint32
	queuedAt  time.Time
	startedAt time.Time
	active    bool
}

func newRuntimeDebugState() *runtimeDebugState {
	return &runtimeDebugState{
		readerPhase:   "created",
		readerPhaseAt: time.Now(),
		dataTasks:     make(map[uint64]*dataDebugTask),
	}
}

func (d *runtimeDebugState) setReaderPhase(phase string) {
	d.mu.Lock()
	if d.readerPhase != phase {
		d.readerPhase = phase
		d.readerPhaseAt = time.Now()
	}
	d.mu.Unlock()
}

func (d *runtimeDebugState) setQueues(heartbeat, lifecycle, dataIngress, dataCap int) {
	d.mu.Lock()
	d.heartbeatQueueLen = heartbeat
	d.lifecycleQueueLen = lifecycle
	d.dataIngressLen = dataIngress
	d.dataIngressCap = dataCap
	d.mu.Unlock()
}

func (d *runtimeDebugState) setControlQueueLen(length int, lifecycle bool) {
	d.mu.Lock()
	if lifecycle {
		d.lifecycleQueueLen = length
	} else {
		d.heartbeatQueueLen = length
	}
	d.mu.Unlock()
}

func (d *runtimeDebugState) setDataIngress(length, capacity int) {
	d.mu.Lock()
	d.dataIngressLen = length
	d.dataIngressCap = capacity
	d.mu.Unlock()
}

func (d *runtimeDebugState) setDataSlots(used, capacity int) {
	d.mu.Lock()
	d.dataSlotsUsed = used
	d.dataSlotsCap = capacity
	d.mu.Unlock()
}

func (d *runtimeDebugState) setCurrentControl(frame controlFrame) {
	d.mu.Lock()
	d.currentControl = &controlDebugTask{
		opCode:    frame.frame.Header.OpCode,
		requestID: frame.frame.Header.RequestID,
		startedAt: time.Now(),
	}
	d.mu.Unlock()
}

func (d *runtimeDebugState) clearCurrentControl() {
	d.mu.Lock()
	d.currentControl = nil
	d.mu.Unlock()
}

func (d *runtimeDebugState) admitData(frame Frame) uint64 {
	id := d.nextTaskID.Add(1)
	d.mu.Lock()
	d.dataTasks[id] = &dataDebugTask{
		opCode:    frame.Header.OpCode,
		requestID: frame.Header.RequestID,
		offset:    dataOffset(frame.Body),
		length:    dataLength(frame.Body),
		queuedAt:  time.Now(),
	}
	d.mu.Unlock()
	return id
}

func (d *runtimeDebugState) startData(id uint64) {
	d.mu.Lock()
	if task := d.dataTasks[id]; task != nil {
		task.active = true
		task.startedAt = time.Now()
	}
	d.mu.Unlock()
}

func (d *runtimeDebugState) finishData(id uint64) {
	d.mu.Lock()
	delete(d.dataTasks, id)
	d.mu.Unlock()
}

func (d *runtimeDebugState) snapshot(now time.Time) runtimeDebugFields {
	d.mu.Lock()
	defer d.mu.Unlock()

	fields := runtimeDebugFields{
		ReaderPhase:         d.readerPhase,
		ReaderPhaseAge:      now.Sub(d.readerPhaseAt),
		HeartbeatQueueLen:   d.heartbeatQueueLen,
		LifecycleQueueLen:   d.lifecycleQueueLen,
		DataIngressQueueLen: d.dataIngressLen,
		DataIngressQueueCap: d.dataIngressCap,
		DataSlotsUsed:       d.dataSlotsUsed,
		DataSlotsCap:        d.dataSlotsCap,
	}
	if d.currentControl != nil {
		fields.CurrentControlOpCode = d.currentControl.opCode
		fields.CurrentControlRequestID = d.currentControl.requestID
		fields.CurrentControlAge = now.Sub(d.currentControl.startedAt)
	}

	var oldestPending time.Time
	var oldestActive time.Time
	for _, task := range d.dataTasks {
		if task.active {
			fields.DataActive++
			if oldestActive.IsZero() || task.startedAt.Before(oldestActive) {
				oldestActive = task.startedAt
				fields.DataOldestActiveOpCode = task.opCode
				fields.DataOldestActiveID = task.requestID
				fields.DataOldestActiveOffset = task.offset
				fields.DataOldestActiveLength = task.length
			}
			continue
		}
		fields.DataPending++
		if oldestPending.IsZero() || task.queuedAt.Before(oldestPending) {
			oldestPending = task.queuedAt
			fields.DataOldestPendingAge = now.Sub(task.queuedAt)
			fields.DataOldestPendingOpCode = task.opCode
			fields.DataOldestPendingID = task.requestID
			fields.DataOldestPendingOffset = task.offset
			fields.DataOldestPendingLength = task.length
		}
	}
	if !oldestActive.IsZero() {
		fields.DataOldestActiveAge = now.Sub(oldestActive)
	}
	return fields
}

type runtimeDebugFields struct {
	ReaderPhase             string
	ReaderPhaseAge          time.Duration
	HeartbeatQueueLen       int
	LifecycleQueueLen       int
	DataIngressQueueLen     int
	DataIngressQueueCap     int
	DataSlotsUsed           int
	DataSlotsCap            int
	DataPending             int
	DataActive              int
	DataOldestPendingAge    time.Duration
	DataOldestActiveAge     time.Duration
	DataOldestPendingOpCode uint8
	DataOldestPendingID     uint64
	DataOldestPendingOffset uint64
	DataOldestPendingLength uint32
	DataOldestActiveOpCode  uint8
	DataOldestActiveID      uint64
	DataOldestActiveOffset  uint64
	DataOldestActiveLength  uint32
	CurrentControlOpCode    uint8
	CurrentControlRequestID uint64
	CurrentControlAge       time.Duration
}

func dataOffset(body []byte) uint64 {
	if len(body) < 8 {
		return 0
	}
	return binary.BigEndian.Uint64(body[:8])
}

func dataLength(body []byte) uint32 {
	if len(body) < 12 {
		return 0
	}
	return binary.BigEndian.Uint32(body[8:12])
}
