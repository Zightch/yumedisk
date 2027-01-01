package sessionio

import (
	"errors"
	"io"
	"net"

	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/frameclass"
)

func (r *Runtime) Run() error {
	defer r.workerWG.Wait()
	controls := r.startControlLanes()
	data := r.startDataPipeline()
	buffer := make([]byte, frame.MaxPayloadSize)

	for r.ctx.Err() == nil {
		payload, err := frame.ReadFrameInto(r.conn, buffer)
		if err != nil {
			if r.ctx.Err() != nil {
				return r.terminalError()
			}
			if errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
				r.stop(nil)
				return r.terminalError()
			}
			r.stop(err)
			return err
		}

		classified, err := frameclass.ClassifyFrame(append([]byte(nil), payload...), r.profile)
		if err != nil {
			r.stop(err)
			return err
		}
		status := r.dispatch(classified, controls, data)
		if status != proto.StatusOK {
			if err := r.writer.Take(r.ctx, proto.BuildErrorResponse(classified.Frame.Header, status), nil); err != nil {
				if r.ctx.Err() == nil {
					r.stop(err)
				}
				return r.terminalError()
			}
		}
	}
	return r.terminalError()
}

// Classification errors must not mutate session state or enter a worker.
func (r *Runtime) dispatch(c frameclass.ClassifiedFrame, controls *controlLanes, data dataPipeline) uint16 {
	if c.ResponseStatus != proto.StatusOK {
		return c.ResponseStatus
	}
	switch c.Lane {
	case frameclass.FrameLaneDescribe:
		return r.startDescribe(c.Frame, controls.describes)
	case frameclass.FrameLaneSessionControl:
		return r.startControl(c.Frame)
	case frameclass.FrameLaneData:
		return r.enqueueData(c.Frame, data)
	default:
		r.enqueueControl(c, controls)
		return proto.StatusOK
	}
}
