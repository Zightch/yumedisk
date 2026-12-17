package sessionio

import (
	"context"
	"errors"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

type dataTask struct {
	ctx                 context.Context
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
) {
	queues := make(map[uint64]*dataSessionQueue)
	busy := make([]bool, len(workers))
	for {
		for r.dispatchDataTask(queues, workers, busy) {
		}

		select {
		case <-r.done:
			return
		case ingress := <-payloads:
			header := ingress.frame.Header
			queue := queues[header.SessionID]
			if queue == nil {
				queue = &dataSessionQueue{}
				queues[header.SessionID] = queue
			}
			queue.pending = append(queue.pending, &dataTask{ctx: ingress.ctx,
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
		}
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
			ctx := task.ctx
			if ctx == nil {
				ctx = r.ctx
			}
			response, err := r.handleFrameContext(ctx, task.frame)
			if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
				response, err = nil, nil
			}
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil && !r.isStopped() &&
				!(task.admittedBeforeClose && r.sessionClosed(task.sessionID)) {
				if err := r.writer.WriteResponsePayloadContext(ctx, response); err != nil && ctx.Err() == nil {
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
