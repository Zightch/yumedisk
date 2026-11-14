package sessionio

import (
	"fmt"

	"yumedisk/server/internal/proto"
)

func ValidateUrgentControlPayload(payload []byte) error {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return err
	}
	if isUrgentControlHeader(header) {
		return nil
	}
	return fmt.Errorf(
		"urgent control payload rejected: op=%d flags=%d",
		header.OpCode,
		header.Flags,
	)
}

func IsUrgentControlPayload(payload []byte) bool {
	header, err := proto.ParseHeader(payload)
	if err != nil {
		return false
	}
	return isUrgentControlHeader(header)
}

func IsHeartbeatControlPayload(payload []byte) bool {
	header, err := proto.ParseHeader(payload)
	if err != nil || header.Flags != 0 && header.Flags != proto.FlagResponse {
		return false
	}
	return header.OpCode == proto.OpConnHeartbeat || header.OpCode == proto.OpLinkHeartbeat
}

func isUrgentControlHeader(header proto.Header) bool {
	switch header.OpCode {
	case proto.OpAuthStart,
		proto.OpAuthFinish,
		proto.OpSessionOpen,
		proto.OpSessionDescribe,
		proto.OpSessionPause,
		proto.OpSessionResume,
		proto.OpCompactRenegotiate,
		proto.OpConnHeartbeat,
		proto.OpLinkHeartbeat,
		proto.OpStorerRegister:
		return header.Flags == 0 || header.Flags == proto.FlagResponse
	case proto.OpSessionCloseNotice:
		return header.Flags == proto.FlagNotice
	default:
		return false
	}
}
