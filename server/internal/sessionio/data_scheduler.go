package sessionio

import (
	"context"
	"errors"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

type dataTask struct {
	session  *transportSession
	frame    frameclass.Frame
	workerID uint8
}

type dataSessionQueue struct {
	pending     []*dataTask
	activeReads int
	activeWrite bool
}

type dataPipeline struct {
	input chan *dataTask
	slots chan struct{}
}

func (r *Runtime) startDataPipeline() dataPipeline {
	queue := dataPipeline{
		input: make(chan *dataTask, dataPipelineCapacity),
		slots: make(chan struct{}, dataPipelineCapacity),
	}
	completions := make(chan *dataTask, dataWorkerCapacity)
	workers := make([]chan *dataTask, dataWorkerCapacity)
	for i := range workers {
		workers[i] = make(chan *dataTask, 1)
		r.workerWG.Add(1)
		go func(tasks <-chan *dataTask) {
			defer r.workerWG.Done()
			r.runDataWorker(tasks, completions)
		}(workers[i])
	}
	r.workerWG.Add(1)
	go func() {
		defer r.workerWG.Done()
		r.runDataScheduler(queue, completions, workers)
	}()
	return queue
}

func (r *Runtime) enqueueData(f frameclass.Frame, queue dataPipeline) uint16 {
	s, status := r.admit(&f)
	if status != proto.StatusOK {
		return status
	}
	select {
	case queue.slots <- struct{}{}:
		// Each queued or executing task owns one slot. The input channel
		// has the same capacity, so this send cannot block.
		queue.input <- &dataTask{session: s, frame: f}
	case <-r.ctx.Done():
	}
	return proto.StatusOK
}

func (r *Runtime) runDataScheduler(
	pipeline dataPipeline,
	completions <-chan *dataTask,
	workers []chan *dataTask,
) {
	queues := make(map[uint64]*dataSessionQueue)
	busy := make([]bool, len(workers))
	for {
		for r.dispatchDataTask(queues, workers, busy) {
		}

		select {
		case <-r.ctx.Done():
			return
		case ingress := <-pipeline.input:
			header := ingress.frame.Header
			queue := queues[header.SessionID]
			if queue == nil {
				queue = &dataSessionQueue{}
				queues[header.SessionID] = queue
			}
			queue.pending = append(queue.pending, ingress)
		case task := <-completions:
			if task.workerID == 0 || int(task.workerID) > len(busy) || !busy[task.workerID-1] {
				r.stop(errors.New("data scheduler worker accounting mismatch"))
				return
			}
			busy[task.workerID-1] = false
			r.complete(&task.session.replies)
			queue := queues[task.frame.Header.SessionID]
			if queue == nil {
				continue
			}
			switch task.frame.Header.OpCode {
			case proto.OpReadAt:
				if queue.activeReads > 0 {
					queue.activeReads--
				}
			case proto.OpWriteAt:
				queue.activeWrite = false
			}
			select {
			case <-pipeline.slots:
			default:
				r.stop(errors.New("data scheduler slot accounting mismatch"))
				return
			}
			if len(queue.pending) == 0 && queue.activeReads == 0 && !queue.activeWrite {
				delete(queues, task.frame.Header.SessionID)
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
		if task.frame.Header.OpCode == proto.OpReadAt && queue.activeWrite {
			continue
		}
		if task.frame.Header.OpCode == proto.OpWriteAt && (queue.activeWrite || queue.activeReads != 0) {
			continue
		}
		if task.frame.Header.OpCode != proto.OpReadAt && task.frame.Header.OpCode != proto.OpWriteAt {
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

		queue.pending[0] = nil
		queue.pending = queue.pending[1:]
		if task.frame.Header.OpCode == proto.OpReadAt {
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
		case <-r.ctx.Done():
			return
		case task := <-tasks:
			ctx := task.session.ctx
			task.frame.BandwidthGbps = r.bandwidth.Gbps()
			var response []byte
			err := ctx.Err()
			if err == nil {
				response, err = r.handler.HandleFrame(ctx, task.frame)
			}
			if task.frame.Enqueued != nil {
				task.frame.Enqueued()
			}
			if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
				response, err = nil, nil
			}
			if err != nil {
				r.stop(err)
				return
			}
			if response != nil && ctx.Err() == nil {
				if err := r.writer.Take(ctx, response, nil); err != nil && ctx.Err() == nil {
					r.stop(err)
					return
				}
			}
			select {
			case completions <- task:
			case <-r.ctx.Done():
				return
			}
		}
	}
}
