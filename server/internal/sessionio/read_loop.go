package sessionio

import (
	"errors"
	"io"
	"net"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

func (r *Runtime) Run() error {
	heartbeats := make(chan controlFrame, heartbeatLaneCapacity)
	lifecycle := make(chan controlFrame, lifecycleLaneCapacity)
	data := make(chan dataIngress, dataPipelineCapacity)
	dataSlots := make(chan struct{}, dataPipelineCapacity)
	dataCompletions := make(chan *dataTask, dataWorkerCapacity)
	dataWorkers := make([]chan *dataTask, dataWorkerCapacity)
	for index := range dataWorkers {
		dataWorkers[index] = make(chan *dataTask, 1)
		go r.runDataWorker(dataWorkers[index], dataCompletions)
	}

	go r.runLane(heartbeats)
	go r.runLifecycleLane(lifecycle)
	go r.runDataScheduler(data, dataSlots, dataCompletions, dataWorkers, r.idleRequests)

	buffer := make([]byte, frame.MaxPayloadSize)

	for {
		conn := r.currentConn()
		if conn == nil {
			return nil
		}
		payload, err := frame.ReadFrameInto(conn, buffer)
		if err != nil {
			if r.isStopped() {
				return r.terminalError()
			}
			if errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
				r.stop(nil)
				return r.terminalError()
			}
			r.stop(err)
			return err
		}

		frame := append([]byte(nil), payload...)
		classified, err := frameclass.ClassifyFrame(frame, r.profile)
		if err != nil {
			r.stop(err)
			return err
		}
		if classified.ResponseStatus != 0 {
			if err := r.writer.WriteResponsePayload(proto.BuildErrorResponse(
				classified.Frame.Header,
				classified.ResponseStatus,
			)); err != nil {
				r.stop(err)
				return err
			}
			continue
		}
		if classified.Frame.Header.OpCode == proto.OpSessionCloseNotice &&
			classified.Frame.Header.Flags == proto.FlagNotice {
			r.beginSessionClose(classified.Frame.Header.SessionID)
		}
		lane := classified.Lane
		var target chan controlFrame
		switch lane {
		case frameclass.FrameLaneHeartbeat:
			target = heartbeats
		case frameclass.FrameLaneLifecycle:
			target = lifecycle
		}
		if lane == frameclass.FrameLaneData {
			select {
			case dataSlots <- struct{}{}:
			case <-r.done:
				return r.terminalError()
			}
			select {
			case data <- dataIngress{
				frame:               classified.Frame,
				admittedBeforeClose: !r.sessionCloseStarted(classified.Frame.Header.SessionID),
			}:
			case <-r.done:
				<-dataSlots
				return r.terminalError()
			}
			continue
		}

		r.metrics.observeControlRead()
		control := controlFrame{frame: classified.Frame, readAt: time.Now()}
		select {
		case target <- control:
		case <-r.done:
			return r.terminalError()
		}
	}
}

type controlFrame struct {
	frame  frameclass.Frame
	readAt time.Time
}

type dataIngress struct {
	frame               frameclass.Frame
	admittedBeforeClose bool
}
