package gateway

import (
	"errors"
	"fmt"
	"net"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

const registerResponseTimeout = 5 * time.Second

type RegisterInfo struct {
	GatewayToken string
	DiskID       string
	AuthVerifier [64]byte
}

type RegisterClient struct {
	request proto.StorerRegisterRequest
}

type registerBootstrapFatalError struct {
	cause error
}

func (e *registerBootstrapFatalError) Error() string {
	return e.cause.Error()
}

func (e *registerBootstrapFatalError) Unwrap() error {
	return e.cause
}

func IsRegisterBootstrapFatal(err error) bool {
	var target *registerBootstrapFatalError
	return errors.As(err, &target)
}

func NewRegisterClient(info RegisterInfo) *RegisterClient {
	return &RegisterClient{
		request: proto.StorerRegisterRequest{
			GatewayToken: info.GatewayToken,
			DiskID:       info.DiskID,
			AuthVerifier: info.AuthVerifier,
		},
	}
}

func (c *RegisterClient) Register(conn net.Conn) error {
	registerReq := proto.BuildStorerRegisterRequestBody(c.request)
	registerPayload := make([]byte, proto.HeaderSize+len(registerReq))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpStorerRegister,
		RequestID:       1,
	}, registerPayload)
	copy(registerPayload[proto.HeaderSize:], registerReq)
	if err := transport.WriteFrame(conn, registerPayload); err != nil {
		return fmt.Errorf("write register request: %w", err)
	}

	if err := conn.SetReadDeadline(time.Now().Add(registerResponseTimeout)); err != nil {
		return fmt.Errorf("set register response deadline: %w", err)
	}
	defer conn.SetReadDeadline(time.Time{})

	buffer := make([]byte, transport.MaxPayloadSize)
	registerResp, err := transport.ReadFrameInto(conn, buffer)
	if err != nil {
		if netErr, ok := err.(net.Error); ok && netErr.Timeout() {
			return &registerBootstrapFatalError{
				cause: fmt.Errorf("register response timeout after %s", registerResponseTimeout),
			}
		}
		return &registerBootstrapFatalError{
			cause: fmt.Errorf("read register response: %w", err),
		}
	}
	registerHeader, err := proto.ParseHeader(registerResp)
	if err != nil {
		return &registerBootstrapFatalError{
			cause: fmt.Errorf("parse register response: %w", err),
		}
	}
	if err := proto.ValidateResponseHeader(registerHeader); err != nil {
		return &registerBootstrapFatalError{
			cause: fmt.Errorf("validate register response: %w", err),
		}
	}
	if registerHeader.OpCode != proto.OpStorerRegister {
		return &registerBootstrapFatalError{
			cause: fmt.Errorf("register response opcode mismatch: %d", registerHeader.OpCode),
		}
	}
	if registerHeader.StatusCode != proto.StatusOK {
		return &registerBootstrapFatalError{
			cause: fmt.Errorf("register rejected: status=%d", registerHeader.StatusCode),
		}
	}
	return nil
}
