package sessionio

import (
	"context"
	"encoding/binary"
	"errors"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

type sessionIdleRequest struct {
	sessionID uint64
	done      chan struct{}
}

type dataTask struct {
	frame               frameclass.Frame
	sessionID           uint64
	opCode              uint8
	workerID            uint8
	admittedBeforeClose bool
}

type dataSessionQueue struct {
	pending     []*dataTask
	activeReads int
	activeWrite bool
}

func (r *Runtime) runDataScheduler(
	payloads <-chan dataIngress,
	slots chan struct{},
	completions <-chan *dataTask,
	workers []chan *dataTask,
	idleRequests <-chan sessionIdleRequest,
) {
	queues := make(map[uint64]*dataSessionQueue)
	idleWaiters := make(map[uint64][]chan struct{})
	busy := make([]bool, len(workers))
	notifyIdle := func(sessionID uint64) {
		queue := queues[sessionID]
		if queue != nil && (len(queue.pending) > 0 || queue.activeReads > 0 || queue.activeWrite) {
			return
		}
		for _, done := range idleWaiters[sessionID] {
			close(done)
		}
		delete(idleWaiters, sessionID)
	}
	for {
		for r.dispatchDataTask(queues, workers, busy) {
		}

		select {
		case <-r.done:
			return
		case req := <-idleRequests:
			if queue := queues[req.sessionID]; queue == nil || (len(queue.pending) == 0 && queue.activeReads == 0 && !queue.activeWrite) {
				close(req.done)
			} else {
				idleWaiters[req.sessionID] = append(idleWaiters[req.sessionID], req.done)
			}
		case ingress := <-payloads:
			header := ingress.frame.Header
			queue := queues[header.SessionID]
			if queue == nil {
				queue = &dataSessionQueue{}
				queues[header.SessionID] = queue
			}
			queue.pending = append(queue.pending, &dataTask{
				frame:               ingress.frame,
				sessionID:           header.SessionID,
				opCode:              header.OpCode,
				admittedBeforeClose: ingress.admittedBeforeClose,
			})
		case task := <-completions:
			if task.workerID == 0 || int(task.workerID) > len(busy) || !busy[task.workerID-1] {
				r.stop(errors.New("data scheduler worker accounting mismatch"))
				return
			}
			busy[task.workerID-1] = false
			r.completeSessionDataTask(task.sessionID)
			queue := queues[task.sessionID]
			if queue == nil {
				continue
			}
			switch task.opCode {
			case proto.OpReadAt:
				if queue.activeReads > 0 {
					queue.activeReads--
				}
			case proto.OpWriteAt:
				queue.activeWrite = false
			}
			select {
			case <-slots:
			default:
				r.stop(errors.New("data scheduler slot accounting mismatch"))
				return
			}
			if len(queue.pending) == 0 && queue.activeReads == 0 && !queue.activeWrite {
				delete(queues, task.sessionID)
			}
			notifyIdle(task.sessionID)
		}
	}
}

// WaitSessionIdle waits until every admitted data task of the session has
// enqueued its response. Pausing uses it before acknowledging, so no frame
// encoded with the old version can appear after the renegotiation.
func (r *Runtime) WaitSessionIdle(sessionID uint64, timeout time.Duration) bool {
	done := make(chan struct{})
	select {
	case r.idleRequests <- sessionIdleRequest{sessionID: sessionID, done: done}:
	case <-r.done:
		return false
	}
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case <-done:
		return true
	case <-timer.C:
		return false
	case <-r.done:
		return false
	}
}

func (r *Runtime) dispatchDataTask(
	queues map[uint64]*dataSessionQueue,
	workers []chan *dataTask,
	busy []bool,
) bool {
	for _, queue := range queues {
		if len(queue.pending) == 0 {
			continue
		}
		task := queue.pending[0]
		if task.opCode == proto.OpReadAt && queue.activeWrite {
			continue
		}
		if task.opCode == proto.OpWriteAt && (queue.activeWrite || queue.activeReads != 0) {
			continue
		}
		if task.opCode != proto.OpReadAt && task.opCode != proto.OpWriteAt {
			r.stop(errors.New("data scheduler received non-data opcode"))
			return false
		}

		dispatched := false
		for index := range workers {
			if busy[index] {
				continue
			}
			task.workerID = uint8(index + 1)
			workers[index] <- task
			busy[index] = true
			dispatched = true
			break
		}
		if !dispatched {
			continue
		}

		queue.pending = queue.pending[1:]
		if task.opCode == proto.OpReadAt {
			queue.activeReads++
		} else {
			queue.activeWrite = true
		}
		return true
	}
	return false
}
func (r *Runtime) runDataWorker(tasks <-chan *dataTask, completions chan<- *dataTask) {
	for {
		select {
		case <-r.done:
			return
		case task := <-tasks:
			if barrier := r.sessionCloseBarrier(task.sessionID); barrier != nil {
				select {
				case <-barrier:
				case <-r.done:
					return
				}
			}
			task.frame.BandwidthGbps = r.bandwidth.Gbps()
			response, err := r.handleDataPayload(task.frame)
			if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
				return
			}
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil && !r.isStopped() &&
				!(task.admittedBeforeClose && r.sessionClosed(task.sessionID)) {
				rawLen := uint32(0)
				if task.frame.Header.OpCode == proto.OpReadAt && len(task.frame.Body) >= proto.ReadBodySize {
					rawLen = binary.BigEndian.Uint32(task.frame.Body[8:12])
				}
				if err := r.writer.WriteResponsePayloadWithMetaContext(
					context.Background(),
					response,
					rawLen,
					r.currentVersion(task.sessionID),
				); err != nil {
					r.stop(err)
					return
				}
			}
			select {
			case completions <- task:
			case <-r.done:
				return
			}
		}
	}
}
