package sessionio

import (
	"errors"
	"io"
	"net"
	"time"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
	"yumedisk/server/internal/sessionio/lane"
)

func (r *Runtime) Run() error {
	heartbeats := make(chan lane.Frame, heartbeatLaneCapacity)
	lifecycle := make(chan lane.Frame, lifecycleLaneCapacity)
	data := make(chan dataIngress, dataPipelineCapacity)
	dataSlots := make(chan struct{}, dataPipelineCapacity)
	dataCompletions := make(chan *dataTask, dataWorkerCapacity)
	dataWorkers := make([]chan *dataTask, dataWorkerCapacity)
	for index := range dataWorkers {
		dataWorkers[index] = make(chan *dataTask, 1)
		go r.runDataWorker(dataWorkers[index], dataCompletions)
	}

	laneRuntime := laneAdapter{runtime: r}
	go lane.RunHeartbeat(laneRuntime, heartbeats)
	go lane.RunLifecycle(laneRuntime, lifecycle)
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
		frameLane := classified.Lane
		var target chan lane.Frame
		switch frameLane {
		case frameclass.FrameLaneHeartbeat:
			target = heartbeats
		case frameclass.FrameLaneLifecycle:
			target = lifecycle
		}
		if frameLane == frameclass.FrameLaneData {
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
		control := lane.Frame{Frame: classified.Frame, ReadAt: time.Now()}
		select {
		case target <- control:
		case <-r.done:
			return r.terminalError()
		}
	}
}

type dataIngress struct {
	frame               frameclass.Frame
	admittedBeforeClose bool
}
