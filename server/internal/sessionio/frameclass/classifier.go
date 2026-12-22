package frameclass

import (
	"errors"
	"fmt"

	"yumedisk/server/internal/proto"
)

var ErrProtocolFrame = errors.New("business frame protocol violation")

// ConnectionProfile describes the business messages accepted on one side of
// a connection.
type ConnectionProfile uint8

const (
	ClientFacingProfile ConnectionProfile = iota
	StorerLinkProfile
	GatewayStorerProfile
)

// Frame is a complete, already framed business message. Production handlers
// can consume the parsed header and body without reparsing the byte stream.
type Frame struct {
	Payload       []byte
	Header        proto.Header
	Body          []byte
	BandwidthGbps float64
	// AdmittedBeforePause is set by the transport runtime for data frames that
	// were read before a SessionPause for the same session reached the read
	// loop. Handlers execute these even while the session pause flag is set;
	// frames read after the pause are rejected with StatusSessionPaused.
	AdmittedBeforePause bool
	// Enqueued releases the forward barrier when a remote writer takes ownership.
	Enqueued func()
}

type FrameLane uint8

const (
	FrameLaneLifecycle FrameLane = iota
	FrameLaneHeartbeat
	FrameLaneData
	FrameLaneDescribe
	FrameLaneSessionControl
)

type ClassifiedFrame struct {
	Frame          Frame
	Lane           FrameLane
	ResponseStatus uint16
}

func ClassifyFrame(payload []byte, profile ConnectionProfile) (ClassifiedFrame, error) {
	frame, err := classifyFrame(payload, profile)
	if err != nil {
		return ClassifiedFrame{}, fmt.Errorf("%w: %v", ErrProtocolFrame, err)
	}
	return frame, nil
}

func classifyFrame(payload []byte, profile ConnectionProfile) (ClassifiedFrame, error) {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return ClassifiedFrame{}, err
	}

	frame := ClassifiedFrame{
		Frame: Frame{
			Payload: payload,
			Header:  header,
			Body:    payload[proto.HeaderSize:],
		},
		Lane: FrameLaneLifecycle,
	}
	if profile == GatewayStorerProfile {
		return classifyGatewayStorer(frame)
	}
	return classifyInboundRequest(frame, profile)
}

func classifyInboundRequest(frame ClassifiedFrame, profile ConnectionProfile) (ClassifiedFrame, error) {
	header := frame.Frame.Header
	switch header.Flags {
	case proto.FlagNotice:
		if err := proto.ValidateNoticeHeader(header); err != nil {
			return ClassifiedFrame{}, fmt.Errorf("invalid notice header: %w", err)
		}
		if !noticeOpcodeAllowed(profile, header.OpCode) {
			return ClassifiedFrame{}, fmt.Errorf("unsupported notice op: %d", header.OpCode)
		}
		if status, err := validateNoticeShape(header, frame.Frame.Body); err != nil {
			return ClassifiedFrame{}, err
		} else if status != 0 {
			return ClassifiedFrame{}, fmt.Errorf("invalid notice shape: status=%d", status)
		}
		frame.Lane = FrameLaneLifecycle
		return frame, nil
	case 0:
		if err := proto.ValidateRequestHeader(header); err != nil {
			if header.RequestID != 0 {
				frame.ResponseStatus = proto.StatusBadHeader
				return frame, nil
			}
			return ClassifiedFrame{}, fmt.Errorf("invalid request header: %w", err)
		}
	default:
		if header.RequestID != 0 {
			frame.ResponseStatus = proto.StatusBadHeader
			return frame, nil
		}
		return ClassifiedFrame{}, fmt.Errorf("invalid inbound flags: %d", header.Flags)
	}

	if !requestOpcodeAllowed(profile, header.OpCode) {
		frame.ResponseStatus = proto.StatusUnsupportedOp
		return frame, nil
	}
	if status := validateRequestShape(profile, header, frame.Frame.Body); status != 0 {
		frame.ResponseStatus = status
		return frame, nil
	}
	frame.Lane = laneForOpcode(header.OpCode)
	return frame, nil
}

func classifyGatewayStorer(frame ClassifiedFrame) (ClassifiedFrame, error) {
	header := frame.Frame.Header
	switch header.Flags {
	case 0:
		if err := proto.ValidateRequestHeader(header); err != nil {
			if header.RequestID != 0 {
				frame.ResponseStatus = proto.StatusBadHeader
				return frame, nil
			}
			return ClassifiedFrame{}, fmt.Errorf("invalid register request header: %w", err)
		}
		if header.OpCode != proto.OpStorerRegister {
			frame.ResponseStatus = proto.StatusInvalidRequest
			return frame, nil
		}
		if status := validateRequestShape(GatewayStorerProfile, header, frame.Frame.Body); status != 0 {
			frame.ResponseStatus = status
			return frame, nil
		}
		return frame, nil
	case proto.FlagNotice:
		if err := proto.ValidateNoticeHeader(header); err != nil {
			return ClassifiedFrame{}, fmt.Errorf("invalid storer notice header: %w", err)
		}
		if status, err := validateNoticeShape(header, frame.Frame.Body); err != nil {
			return ClassifiedFrame{}, err
		} else if status != 0 {
			return ClassifiedFrame{}, fmt.Errorf("invalid storer notice shape: status=%d", status)
		}
		return frame, nil
	case proto.FlagResponse:
		if err := proto.ValidateResponseHeader(header); err != nil {
			return ClassifiedFrame{}, fmt.Errorf("invalid storer response header: %w", err)
		}
		if !responseOpcodeAllowed(header.OpCode) {
			return ClassifiedFrame{}, fmt.Errorf("unsupported storer response op: %d", header.OpCode)
		}
		return frame, nil
	default:
		return ClassifiedFrame{}, fmt.Errorf("invalid storer frame flags: %d", header.Flags)
	}
}

func requestOpcodeAllowed(profile ConnectionProfile, opCode uint8) bool {
	switch profile {
	case ClientFacingProfile:
		switch opCode {
		case proto.OpAuthStart, proto.OpAuthFinish, proto.OpSessionOpen,
			proto.OpSessionDescribe, proto.OpReadAt, proto.OpWriteAt,
			proto.OpConnHeartbeat, proto.OpSessionPause, proto.OpSessionResume,
			proto.OpCompactRenegotiate:
			return true
		}
	case StorerLinkProfile:
		switch opCode {
		case proto.OpSessionOpen, proto.OpSessionDescribe,
			proto.OpReadAt, proto.OpWriteAt, proto.OpLinkHeartbeat,
			proto.OpSessionPause, proto.OpSessionResume, proto.OpCompactRenegotiate:
			return true
		}
	case GatewayStorerProfile:
		return opCode == proto.OpStorerRegister
	}
	return false
}

func responseOpcodeAllowed(opCode uint8) bool {
	switch opCode {
	case proto.OpAuthStart, proto.OpAuthFinish, proto.OpSessionOpen,
		proto.OpSessionDescribe, proto.OpReadAt, proto.OpWriteAt,
		proto.OpConnHeartbeat, proto.OpStorerRegister, proto.OpLinkHeartbeat,
		proto.OpSessionPause, proto.OpSessionResume, proto.OpCompactRenegotiate:
		return true
	default:
		return false
	}
}

func noticeOpcodeAllowed(profile ConnectionProfile, opCode uint8) bool {
	switch profile {
	case ClientFacingProfile, StorerLinkProfile:
		return opCode == proto.OpSessionCloseNotice
	case GatewayStorerProfile:
		return opCode == proto.OpSessionCloseNotice || opCode == proto.OpSessionDataChangedNotice
	default:
		return false
	}
}

func validateRequestShape(profile ConnectionProfile, header proto.Header, body []byte) uint16 {
	if !sessionIDShapeValid(header.OpCode, header.SessionID) {
		return proto.StatusBadHeader
	}

	switch header.OpCode {
	case proto.OpAuthStart:
		if _, err := proto.ParseAuthStartRequestBody(body); err != nil {
			return proto.StatusBadBody
		}
	case proto.OpAuthFinish:
		if _, _, err := proto.ParseAuthFinishRequestBody(body); err != nil {
			return proto.StatusBadBody
		}
	case proto.OpSessionOpen:
		switch profile {
		case ClientFacingProfile:
			if _, err := proto.ParseSessionOpenRequestBody(body); err != nil {
				return proto.StatusBadBody
			}
		default:
			if len(body) != 0 {
				return proto.StatusBadBody
			}
		}
	case proto.OpSessionPause, proto.OpSessionResume, proto.OpConnHeartbeat, proto.OpSessionDescribe:
		if len(body) != 0 {
			return proto.StatusBadBody
		}
	case proto.OpCompactRenegotiate:
		if _, err := proto.ParseCompactVersions(body); err != nil {
			return proto.StatusBadBody
		}
	case proto.OpReadAt:
		if _, _, err := proto.ParseReadBody(body); err != nil {
			return proto.StatusBadBody
		}
	case proto.OpWriteAt:
		if _, _, err := proto.ValidateReadWriteHeader(body); err != nil {
			return proto.StatusBadBody
		}
	case proto.OpLinkHeartbeat:
		if _, err := proto.ParseLinkHeartbeatBody(body); err != nil {
			return proto.StatusBadBody
		}
	case proto.OpStorerRegister:
		if _, err := proto.ParseStorerRegisterRequestBody(body); err != nil {
			return proto.StatusBadBody
		}
	}
	return 0
}

func validateNoticeShape(header proto.Header, body []byte) (uint16, error) {
	if !sessionIDShapeValid(header.OpCode, header.SessionID) {
		return proto.StatusBadHeader, nil
	}
	switch header.OpCode {
	case proto.OpSessionCloseNotice:
		if _, err := proto.ParseSessionCloseNoticeBody(body); err != nil {
			return proto.StatusBadBody, nil
		}
	case proto.OpSessionDataChangedNotice:
		if len(body) != 0 {
			return proto.StatusBadBody, nil
		}
	default:
		return 0, fmt.Errorf("unsupported notice op: %d", header.OpCode)
	}
	return 0, nil
}

func sessionIDShapeValid(opCode uint8, sessionID uint64) bool {
	switch opCode {
	case proto.OpAuthStart, proto.OpAuthFinish, proto.OpSessionOpen,
		proto.OpConnHeartbeat, proto.OpLinkHeartbeat, proto.OpStorerRegister:
		return sessionID == 0
	case proto.OpSessionDescribe, proto.OpReadAt, proto.OpWriteAt,
		proto.OpSessionCloseNotice, proto.OpSessionDataChangedNotice,
		proto.OpSessionPause, proto.OpSessionResume, proto.OpCompactRenegotiate:
		return sessionID != 0
	default:
		return true
	}
}

func laneForOpcode(opCode uint8) FrameLane {
	switch opCode {
	case proto.OpConnHeartbeat, proto.OpLinkHeartbeat:
		return FrameLaneHeartbeat
	case proto.OpReadAt, proto.OpWriteAt:
		return FrameLaneData
	case proto.OpSessionDescribe:
		return FrameLaneDescribe
	case proto.OpSessionPause, proto.OpSessionResume, proto.OpCompactRenegotiate:
		return FrameLaneSessionControl
	default:
		return FrameLaneLifecycle
	}
}
