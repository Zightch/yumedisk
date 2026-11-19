package frameclass

import (
	"encoding/binary"
	"errors"
	"testing"

	"yumedisk/server/internal/proto"
)

func buildPayload(opCode uint8, flags uint8, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	requestID := uint64(1)
	if flags == proto.FlagNotice {
		requestID = 0
	}
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		Flags:           flags,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

func TestClassifyClientProfileValidatesShapeBeforeDispatch(t *testing.T) {
	t.Parallel()

	read := buildPayload(proto.OpReadAt, 0, 7, proto.BuildReadBody(0, 1))
	classified, err := ClassifyFrame(read, ClientFacingProfile)
	if err != nil {
		t.Fatalf("classify read: %v", err)
	}
	if classified.Lane != FrameLaneData || classified.ResponseStatus != 0 {
		t.Fatalf("unexpected read classification: %+v", classified)
	}
	if classified.Frame.Header.OpCode != proto.OpReadAt || len(classified.Frame.Body) != proto.ReadBodySize {
		t.Fatalf("classifier did not retain parsed frame: %+v", classified.Frame)
	}

	heartbeat, err := ClassifyFrame(buildPayload(proto.OpConnHeartbeat, 0, 0, nil), ClientFacingProfile)
	if err != nil {
		t.Fatalf("classify heartbeat: %v", err)
	}
	if heartbeat.Lane != FrameLaneHeartbeat {
		t.Fatalf("heartbeat did not enter heartbeat lane: %+v", heartbeat)
	}
}

func TestClassifyClientProfileAcceptsVersionTwoWritePayload(t *testing.T) {
	t.Parallel()

	body := make([]byte, 13+8)
	binary.BigEndian.PutUint64(body[0:8], 0)
	binary.BigEndian.PutUint32(body[8:12], 4096)
	body[12] = 6 // v2 shuffle16+zstd-1
	copy(body[13:], []byte("ABCDEFGH"))
	classified, err := ClassifyFrame(buildPayload(proto.OpWriteAt, 0, 7, body), ClientFacingProfile)
	if err != nil {
		t.Fatalf("classify v2 write: %v", err)
	}
	if classified.ResponseStatus != 0 || classified.Lane != FrameLaneData {
		t.Fatalf("v2 write should reach the data plane: %+v", classified)
	}
}

func TestClassifyProfilesUseTheirSessionOpenBodyContract(t *testing.T) {
	t.Parallel()

	clientOpen, err := ClassifyFrame(
		buildPayload(proto.OpSessionOpen, 0, 0, proto.BuildSessionOpenRequestBody(9)),
		ClientFacingProfile,
	)
	if err != nil || clientOpen.ResponseStatus != 0 {
		t.Fatalf("client session open rejected: frame=%+v err=%v", clientOpen, err)
	}

	clientEmptyOpen, err := ClassifyFrame(
		buildPayload(proto.OpSessionOpen, 0, 0, nil),
		ClientFacingProfile,
	)
	if err != nil || clientEmptyOpen.ResponseStatus != proto.StatusBadBody {
		t.Fatalf("client empty session open status=%d err=%v", clientEmptyOpen.ResponseStatus, err)
	}

	storerOpen, err := ClassifyFrame(
		buildPayload(proto.OpSessionOpen, 0, 0, nil),
		StorerLinkProfile,
	)
	if err != nil || storerOpen.ResponseStatus != 0 {
		t.Fatalf("storer session open rejected: frame=%+v err=%v", storerOpen, err)
	}

	storerVersionOpen, err := ClassifyFrame(
		buildPayload(proto.OpSessionOpen, 0, 0, proto.BuildCompactVersionsBody(proto.DefaultCompactVersions())),
		StorerLinkProfile,
	)
	if err != nil || storerVersionOpen.ResponseStatus != proto.StatusBadBody {
		t.Fatalf("storer version-shaped session open status=%d err=%v", storerVersionOpen.ResponseStatus, err)
	}
}

func TestClassifyInvalidRequestGetsResponseAndInvalidNoticeCloses(t *testing.T) {
	t.Parallel()

	badRead, err := ClassifyFrame(buildPayload(proto.OpReadAt, 0, 7, []byte{1}), ClientFacingProfile)
	if err != nil || badRead.ResponseStatus != proto.StatusBadBody {
		t.Fatalf("bad read status=%d err=%v", badRead.ResponseStatus, err)
	}

	badHeartbeat, err := ClassifyFrame(buildPayload(proto.OpConnHeartbeat, 0, 7, nil), ClientFacingProfile)
	if err != nil || badHeartbeat.ResponseStatus != proto.StatusBadHeader {
		t.Fatalf("bad heartbeat status=%d err=%v", badHeartbeat.ResponseStatus, err)
	}

	unsupported, err := ClassifyFrame(buildPayload(0x7f, 0, 0, nil), ClientFacingProfile)
	if err != nil || unsupported.ResponseStatus != proto.StatusUnsupportedOp {
		t.Fatalf("unsupported opcode status=%d err=%v", unsupported.ResponseStatus, err)
	}

	badNotice, err := ClassifyFrame(
		buildPayload(proto.OpSessionCloseNotice, proto.FlagNotice, 7, nil),
		ClientFacingProfile,
	)
	if err == nil || !errors.Is(err, ErrProtocolFrame) {
		t.Fatalf("malformed notice did not become protocol close: frame=%+v err=%v", badNotice, err)
	}
}

func TestClassifyGatewayStorerProfileSeparatesRegisterAndResponses(t *testing.T) {
	t.Parallel()

	register := proto.BuildStorerRegisterRequestBody(proto.StorerRegisterRequest{
		GatewayToken: "token",
		DiskID:       "1234567890abcdef",
	})
	classified, err := ClassifyFrame(buildPayload(proto.OpStorerRegister, 0, 0, register), GatewayStorerProfile)
	if err != nil || classified.ResponseStatus != 0 {
		t.Fatalf("valid register rejected: frame=%+v err=%v", classified, err)
	}

	response := proto.BuildSuccessResponse(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          proto.OpReadAt,
		RequestID:       3,
		SessionID:       7,
	}, nil)
	classified, err = ClassifyFrame(response, GatewayStorerProfile)
	if err != nil || classified.Frame.Header.Flags != proto.FlagResponse {
		t.Fatalf("valid response rejected: frame=%+v err=%v", classified, err)
	}

	dataNotice := buildPayload(proto.OpSessionDataChangedNotice, proto.FlagNotice, 7, nil)
	classified, err = ClassifyFrame(dataNotice, GatewayStorerProfile)
	if err != nil || classified.Frame.Header.OpCode != proto.OpSessionDataChangedNotice {
		t.Fatalf("valid data notice rejected: frame=%+v err=%v", classified, err)
	}
}
