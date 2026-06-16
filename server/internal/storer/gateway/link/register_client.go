package gateway

import (
	"errors"
	"fmt"
	"net"
	"time"

	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/transport"
)

const defaultRegisterResponseTimeout = 5 * time.Second

type RegisterInfo struct {
	GatewayToken string
	DiskID       string
	AuthVerifier [64]byte
}

type RegisterClient struct {
	request         proto.StorerRegisterRequest
	responseTimeout time.Duration
}

type bootstrapFatalError struct {
	cause error
}

func (e *bootstrapFatalError) Error() string {
	return e.cause.Error()
}

func (e *bootstrapFatalError) Unwrap() error {
	return e.cause
}

func IsBootstrapFatal(err error) bool {
	var target *bootstrapFatalError
	return errors.As(err, &target)
}

func newBootstrapFatalError(cause error) error {
	return &bootstrapFatalError{cause: cause}
}

func NewRegisterClient(info RegisterInfo) *RegisterClient {
	return &RegisterClient{
		request: proto.StorerRegisterRequest{
			GatewayToken: info.GatewayToken,
			DiskID:       info.DiskID,
			AuthVerifier: info.AuthVerifier,
		},
		responseTimeout: defaultRegisterResponseTimeout,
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

	if err := conn.SetReadDeadline(time.Now().Add(c.responseTimeout)); err != nil {
		return fmt.Errorf("set register response deadline: %w", err)
	}
	defer conn.SetReadDeadline(time.Time{})

	buffer := make([]byte, transport.MaxPayloadSize)
	registerResp, err := transport.ReadFrameInto(conn, buffer)
	if err != nil {
		var netErr net.Error
		if errors.As(err, &netErr) && netErr.Timeout() {
			return newBootstrapFatalError(
				fmt.Errorf("register response timeout after %s", c.responseTimeout),
			)
		}
		return newBootstrapFatalError(fmt.Errorf("read register response: %w", err))
	}
	registerHeader, err := proto.ParseHeader(registerResp)
	if err != nil {
		return newBootstrapFatalError(fmt.Errorf("parse register response: %w", err))
	}
	if err := proto.ValidateResponseHeader(registerHeader); err != nil {
		return newBootstrapFatalError(fmt.Errorf("validate register response: %w", err))
	}
	if registerHeader.OpCode != proto.OpStorerRegister {
		return newBootstrapFatalError(
			fmt.Errorf("register response opcode mismatch: %d", registerHeader.OpCode),
		)
	}
	if registerHeader.StatusCode != proto.StatusOK {
		return newBootstrapFatalError(
			fmt.Errorf("register rejected: status=%d", registerHeader.StatusCode),
		)
	}
	return nil
}
