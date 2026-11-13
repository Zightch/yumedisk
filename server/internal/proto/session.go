package proto

import (
	"encoding/binary"
	"errors"

	"yumedisk/compact"
)

const (
	SessionOpenRequestHeaderSize  = 9
	SessionOpenResponseHeaderSize = 4
	MaxCompactVersions            = 64
	SessionOpenWarningNone        = 0
	SessionOpenWarningNoCommon    = 1
	SessionDescribeResponseSize   = 28
	SessionFlagReadOnly           = 1 << 0
	LinkHeartbeatBodySize         = 8
	SessionCloseNoticeSize        = 2
	ReadBodySize                  = 12
	WriteBodyHeaderSize           = 13
	ReadResponseHeaderSize        = 1
	CompressRaw                   = 0
)

var (
	ErrSessionBody            = errors.New("session body invalid")
	ErrCompactVersionMismatch = errors.New("compact version mismatch")
)

const (
	SessionCloseReasonRouteLost               = uint16(1)
	SessionCloseReasonGatewayShutdown         = uint16(2)
	SessionCloseReasonUpstreamSessionClosed   = uint16(3)
	SessionCloseReasonClientConnectionReplace = uint16(4)
	SessionCloseReasonNormalClose             = uint16(5)
	SessionCloseReasonProtocolError           = uint16(6)
)

func DefaultCompactVersions() []uint16 {
	return []uint16{compact.VersionRaw, compact.VersionV1, compact.VersionV2, compact.VersionV3}
}

func ServerCompactVersions(config DataPlaneConfig) []uint16 {
	if !config.CompressionEnabled {
		return []uint16{compact.VersionRaw}
	}
	return DefaultCompactVersions()
}

func ParseSessionOpenRequestBody(body []byte) (uint64, error) {
	authID, _, err := ParseSessionOpenRequestBodyWithCompactVersions(body)
	return authID, err
}

func ParseSessionOpenRequestBodyWithCompactVersions(body []byte) (uint64, []uint16, error) {
	if len(body) < SessionOpenRequestHeaderSize {
		return 0, nil, ErrSessionBody
	}
	authID := binary.BigEndian.Uint64(body[0:8])
	if authID == 0 {
		return 0, nil, ErrSessionBody
	}
	versions, err := ParseCompactVersions(body[8:])
	if err != nil {
		return 0, nil, err
	}
	return authID, versions, nil
}

func BuildSessionOpenRequestBody(authID uint64, compactVersions ...uint16) []byte {
	if len(compactVersions) == 0 {
		compactVersions = DefaultCompactVersions()
	}
	versionsBody := BuildCompactVersionsBody(compactVersions)
	body := make([]byte, 8+len(versionsBody))
	binary.BigEndian.PutUint64(body[0:8], authID)
	copy(body[8:], versionsBody)
	return body
}

func ParseCompactVersions(body []byte) ([]uint16, error) {
	if len(body) < 1 {
		return nil, ErrSessionBody
	}
	count := int(body[0])
	if count == 0 || count > MaxCompactVersions {
		return nil, ErrSessionBody
	}
	if len(body) != 1+count*2 {
		return nil, ErrSessionBody
	}
	versions := make([]uint16, count)
	for index := range versions {
		versions[index] = binary.BigEndian.Uint16(body[1+index*2:])
	}
	if !compact.ValidateVersions(versions) {
		return nil, ErrSessionBody
	}
	return versions, nil
}

func BuildCompactVersionsBody(compactVersions []uint16) []byte {
	body := make([]byte, 1+len(compactVersions)*2)
	body[0] = byte(len(compactVersions))
	for index, version := range compactVersions {
		binary.BigEndian.PutUint16(body[1+index*2:], version)
	}
	return body
}

func BuildSessionOpenResponseBody(selected uint16, serverVersions []uint16, warning uint8) []byte {
	body := make([]byte, SessionOpenResponseHeaderSize+len(serverVersions)*2)
	binary.BigEndian.PutUint16(body[0:2], selected)
	body[2] = byte(len(serverVersions))
	body[3] = warning
	for index, version := range serverVersions {
		binary.BigEndian.PutUint16(body[SessionOpenResponseHeaderSize+index*2:], version)
	}
	return body
}

func ParseSessionOpenResponseBody(body []byte) (uint16, []uint16, uint8, error) {
	if len(body) < SessionOpenResponseHeaderSize {
		return 0, nil, 0, ErrSessionBody
	}
	selected := binary.BigEndian.Uint16(body[0:2])
	count := int(body[2])
	warning := body[3]
	if count == 0 || count > MaxCompactVersions || warning > SessionOpenWarningNoCommon {
		return 0, nil, 0, ErrSessionBody
	}
	if len(body) != SessionOpenResponseHeaderSize+count*2 {
		return 0, nil, 0, ErrSessionBody
	}
	versions := make([]uint16, count)
	for index := range versions {
		versions[index] = binary.BigEndian.Uint16(body[SessionOpenResponseHeaderSize+index*2:])
	}
	if !compact.ValidateVersions(versions) {
		return 0, nil, 0, ErrSessionBody
	}
	if selected != 0 && !containsVersion(versions, selected) {
		return 0, nil, 0, ErrSessionBody
	}
	if warning == SessionOpenWarningNoCommon && selected != 0 {
		return 0, nil, 0, ErrSessionBody
	}
	return selected, versions, warning, nil
}

func SelectCompactVersion(client, server []uint16) (uint16, uint8, error) {
	if !compact.ValidateVersions(client) || !compact.ValidateVersions(server) {
		return 0, 0, ErrCompactVersionMismatch
	}
	selected, found := compact.HighestCommon(client, server)
	if found {
		return selected, SessionOpenWarningNone, nil
	}
	warning := uint8(SessionOpenWarningNone)
	if hasPositiveVersion(client) && hasPositiveVersion(server) {
		warning = SessionOpenWarningNoCommon
	}
	return 0, warning, nil
}

func containsVersion(versions []uint16, target uint16) bool {
	for _, version := range versions {
		if version == target {
			return true
		}
	}
	return false
}

func hasPositiveVersion(versions []uint16) bool {
	for _, version := range versions {
		if version > 0 {
			return true
		}
	}
	return false
}

func BuildSessionDescribeResponseBody(diskSize uint64, readOnly bool, backendID [16]byte) []byte {
	body := make([]byte, SessionDescribeResponseSize)
	binary.BigEndian.PutUint64(body[0:8], diskSize)
	if readOnly {
		binary.BigEndian.PutUint16(body[8:10], SessionFlagReadOnly)
	}
	binary.BigEndian.PutUint16(body[10:12], 0)
	copy(body[12:28], backendID[:])
	return body
}

func ParseSessionDescribeResponseBody(body []byte) (diskSize uint64, readOnly bool, backendID [16]byte, err error) {
	if len(body) != SessionDescribeResponseSize {
		return 0, false, [16]byte{}, ErrSessionBody
	}
	diskSize = binary.BigEndian.Uint64(body[0:8])
	flags := binary.BigEndian.Uint16(body[8:10])
	reserved := binary.BigEndian.Uint16(body[10:12])
	if reserved != 0 {
		return 0, false, [16]byte{}, ErrSessionBody
	}
	readOnly = flags&SessionFlagReadOnly != 0
	copy(backendID[:], body[12:28])
	return diskSize, readOnly, backendID, nil
}

func ParseLinkHeartbeatBody(body []byte) (uint64, error) {
	if len(body) != LinkHeartbeatBodySize {
		return 0, ErrSessionBody
	}
	return binary.BigEndian.Uint64(body), nil
}

func BuildLinkHeartbeatBody(nonce uint64) []byte {
	body := make([]byte, LinkHeartbeatBodySize)
	binary.BigEndian.PutUint64(body, nonce)
	return body
}

func BuildSessionCloseNoticeBody(reason uint16) []byte {
	body := make([]byte, SessionCloseNoticeSize)
	binary.BigEndian.PutUint16(body[0:2], reason)
	return body
}

func ParseSessionCloseNoticeBody(body []byte) (uint16, error) {
	if len(body) != SessionCloseNoticeSize {
		return 0, ErrSessionBody
	}
	return binary.BigEndian.Uint16(body[0:2]), nil
}

// ValidateReadWriteHeader 只校验写请求头部，不解码 payload。
// payload 的压缩码属于会话的 compact 版本，必须留给数据面按版本解码。
func ValidateReadWriteHeader(body []byte) (offset uint64, length uint32, err error) {
	if len(body) < WriteBodyHeaderSize {
		return 0, 0, ErrSessionBody
	}
	if len(body) > WriteBodyHeaderSize+int(MaxDataPlaneRawBytes) {
		return 0, 0, ErrSessionBody
	}
	offset = binary.BigEndian.Uint64(body[0:8])
	length = binary.BigEndian.Uint32(body[8:12])
	if length == 0 || length > MaxDataPlaneRawBytes {
		return 0, 0, ErrSessionBody
	}
	return offset, length, nil
}

func ParseReadWriteBody(body []byte) (offset uint64, length uint32, data []byte, err error) {
	if len(body) < WriteBodyHeaderSize {
		return 0, 0, nil, ErrSessionBody
	}

	offset = binary.BigEndian.Uint64(body[0:8])
	length = binary.BigEndian.Uint32(body[8:12])
	data, err = decodeDataPlanePayload(body[12], body[13:], length)
	if err != nil {
		return 0, 0, nil, err
	}
	return offset, length, data, nil
}

func ParseReadWriteBodyForVersion(body []byte, version uint16) (offset uint64, length uint32, data []byte, err error) {
	if version != compact.VersionRaw && version != compact.VersionV1 && version != compact.VersionV2 && version != compact.VersionV3 {
		return 0, 0, nil, ErrSessionBody
	}
	if len(body) < WriteBodyHeaderSize {
		return 0, 0, nil, ErrSessionBody
	}
	offset = binary.BigEndian.Uint64(body[0:8])
	length = binary.BigEndian.Uint32(body[8:12])
	data, err = decodeDataPlanePayloadForVersion(body[12], body[13:], length, version)
	if err != nil {
		return 0, 0, nil, err
	}
	return offset, length, data, nil
}

func ParseReadBody(body []byte) (offset uint64, length uint32, err error) {
	if len(body) != ReadBodySize {
		return 0, 0, ErrSessionBody
	}
	offset = binary.BigEndian.Uint64(body[0:8])
	length = binary.BigEndian.Uint32(body[8:12])
	return offset, length, nil
}

func BuildReadBody(offset uint64, length uint32) []byte {
	body := make([]byte, ReadBodySize)
	binary.BigEndian.PutUint64(body[0:8], offset)
	binary.BigEndian.PutUint32(body[8:12], length)
	return body
}

func BuildReadResponseBody(data []byte) []byte {
	return BuildReadResponseBodyWithConfig(data, DefaultDataPlaneConfig())
}

func BuildReadResponseBodyWithConfig(data []byte, config DataPlaneConfig) []byte {
	return buildReadResponseBody(data, compact.VersionV1, config)
}

func buildReadResponseBody(data []byte, version uint16, config DataPlaneConfig) []byte {
	compress, payload, err := encodeDataPlanePayloadForVersion(data, version, config)
	if err != nil {
		compress, payload = CompressRaw, append([]byte(nil), data...)
	}
	body := make([]byte, ReadResponseHeaderSize+len(payload))
	body[0] = compress
	copy(body[ReadResponseHeaderSize:], payload)
	return body
}

func BuildReadResponseBodyForVersion(data []byte, version uint16, config DataPlaneConfig) ([]byte, error) {
	if version != compact.VersionRaw && version != compact.VersionV1 && version != compact.VersionV2 && version != compact.VersionV3 {
		return nil, ErrSessionBody
	}
	return buildReadResponseBody(data, version, config), nil
}

func ParseReadResponseBody(body []byte, expectedLength uint32) ([]byte, error) {
	if len(body) < ReadResponseHeaderSize {
		return nil, ErrSessionBody
	}
	return decodeDataPlanePayload(body[0], body[ReadResponseHeaderSize:], expectedLength)
}

func ParseReadResponseBodyForVersion(body []byte, expectedLength uint32, version uint16) ([]byte, error) {
	if len(body) < ReadResponseHeaderSize {
		return nil, ErrSessionBody
	}
	return decodeDataPlanePayloadForVersion(body[0], body[ReadResponseHeaderSize:], expectedLength, version)
}

func BuildReadWriteBody(offset uint64, length uint32) []byte {
	body := make([]byte, WriteBodyHeaderSize)
	binary.BigEndian.PutUint64(body[0:8], offset)
	binary.BigEndian.PutUint32(body[8:12], length)
	body[12] = CompressRaw
	return body
}
