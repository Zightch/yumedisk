package proto

import (
	"bytes"
	"encoding/binary"
	"sync"

	"yumedisk/compact"
)

const (
	MaxDataPlaneRawBytes uint32 = 60 * 1024
	CompressSolidByte    byte   = 255
)

type DataPlaneConfig struct {
	CompressionEnabled bool
}

func DefaultDataPlaneConfig() DataPlaneConfig {
	return DataPlaneConfig{CompressionEnabled: true}
}

// compactV1Pool keeps the v1 encoder/decoder state reusable. Version 0 is
// implemented here natively and never enters this pool.
var compactV1Pool = sync.Pool{
	New: func() any { return nil },
}

func acquireCompactV1() (*compact.Context, error) {
	if value := compactV1Pool.Get(); value != nil {
		return value.(*compact.Context), nil
	}
	return compact.NewContext(compact.VersionV1)
}

func releaseCompactV1(context *compact.Context) {
	compactV1Pool.Put(context)
}

var compactV2Pool = sync.Pool{
	New: func() any { return nil },
}

func acquireCompactV2() (*compact.Context, error) {
	if value := compactV2Pool.Get(); value != nil {
		return value.(*compact.Context), nil
	}
	return compact.NewContext(compact.VersionV2)
}

func releaseCompactV2(context *compact.Context) {
	compactV2Pool.Put(context)
}

var compactV3Pool = sync.Pool{
	New: func() any { return nil },
}

func acquireCompactV3() (*compact.Context, error) {
	if value := compactV3Pool.Get(); value != nil {
		return value.(*compact.Context), nil
	}
	return compact.NewContext(compact.VersionV3)
}

func releaseCompactV3(context *compact.Context) {
	compactV3Pool.Put(context)
}

func encodeDataPlanePayload(data []byte) (byte, []byte) {
	code, body, _ := encodeDataPlanePayloadForVersion(
		data,
		compact.VersionV1,
		DefaultDataPlaneConfig(),
		0,
	)
	return code, body
}

func encodeDataPlanePayloadForVersion(
	data []byte,
	version uint16,
	config DataPlaneConfig,
	gbps float64,
) (byte, []byte, error) {
	if code, body, handled := encodeRawOrSolid(data); handled {
		return code, body, nil
	}
	switch version {
	case compact.VersionRaw:
		return CompressRaw, bytes.Clone(data), nil
	case compact.VersionV1:
		if !config.CompressionEnabled {
			return CompressRaw, bytes.Clone(data), nil
		}
		context, err := acquireCompactV1()
		if err != nil {
			return 0, nil, err
		}
		code, body, err := context.Encode(data)
		releaseCompactV1(context)
		if err != nil {
			return CompressRaw, bytes.Clone(data), nil
		}
		return code, body, nil
	case compact.VersionV2:
		if !config.CompressionEnabled {
			return CompressRaw, bytes.Clone(data), nil
		}
		context, err := acquireCompactV2()
		if err != nil {
			return 0, nil, err
		}
		code, body, err := context.EncodeAt(data, gbps)
		releaseCompactV2(context)
		if err != nil {
			return CompressRaw, bytes.Clone(data), nil
		}
		return code, body, nil
	case compact.VersionV3:
		if !config.CompressionEnabled {
			return CompressRaw, bytes.Clone(data), nil
		}
		context, err := acquireCompactV3()
		if err != nil {
			return 0, nil, err
		}
		code, body, err := context.EncodeAt(data, gbps)
		releaseCompactV3(context)
		if err != nil {
			return CompressRaw, bytes.Clone(data), nil
		}
		return code, body, nil
	default:
		return 0, nil, ErrSessionBody
	}
}

func encodeRawOrSolid(data []byte) (byte, []byte, bool) {
	if len(data) == 0 {
		return CompressRaw, nil, true
	}
	if isSolidBytePayload(data) {
		return CompressSolidByte, []byte{data[0]}, true
	}
	return 0, nil, false
}

func isSolidBytePayload(data []byte) bool {
	first := data[0]
	for _, value := range data[1:] {
		if value != first {
			return false
		}
	}
	return true
}

func decodeDataPlanePayload(compress byte, payload []byte, expectedLength uint32) ([]byte, error) {
	return decodeDataPlanePayloadForVersion(compress, payload, expectedLength, compact.VersionV1)
}

func decodeDataPlanePayloadForVersion(
	compress byte,
	payload []byte,
	expectedLength uint32,
	version uint16,
) ([]byte, error) {
	if expectedLength == 0 || expectedLength > MaxDataPlaneRawBytes {
		return nil, ErrSessionBody
	}
	if len(payload) > int(MaxDataPlaneRawBytes) {
		return nil, ErrSessionBody
	}

	// 0 raw / 255 solid 是全局固定的码，任何版本都直接走原生路径，
	// 不经过 compact context 池（解压热路径上少一次锁）。
	if compress == CompressRaw || compress == CompressSolidByte {
		return decodeRawOrSolid(compress, payload, expectedLength)
	}

	switch version {
	case compact.VersionRaw:
		return decodeRawOrSolid(compress, payload, expectedLength)
	case compact.VersionV1:
		context, err := acquireCompactV1()
		if err != nil {
			return nil, ErrSessionBody
		}
		decoded, err := context.Decode(compress, payload, int(expectedLength))
		releaseCompactV1(context)
		if err != nil {
			return nil, ErrSessionBody
		}
		return decoded, nil
	case compact.VersionV2:
		context, err := acquireCompactV2()
		if err != nil {
			return nil, ErrSessionBody
		}
		decoded, err := context.Decode(compress, payload, int(expectedLength))
		releaseCompactV2(context)
		if err != nil {
			return nil, ErrSessionBody
		}
		return decoded, nil
	case compact.VersionV3:
		context, err := acquireCompactV3()
		if err != nil {
			return nil, ErrSessionBody
		}
		decoded, err := context.Decode(compress, payload, int(expectedLength))
		releaseCompactV3(context)
		if err != nil {
			return nil, ErrSessionBody
		}
		return decoded, nil
	default:
		return nil, ErrSessionBody
	}
}

func decodeRawOrSolid(compress byte, payload []byte, expectedLength uint32) ([]byte, error) {
	switch compress {
	case CompressRaw:
		if len(payload) != int(expectedLength) {
			return nil, ErrSessionBody
		}
		return bytes.Clone(payload), nil
	case CompressSolidByte:
		if len(payload) != 1 {
			return nil, ErrSessionBody
		}
		return bytes.Repeat(payload, int(expectedLength)), nil
	default:
		return nil, ErrSessionBody
	}
}

func BuildWriteRequestBody(offset uint64, data []byte) []byte {
	return BuildWriteRequestBodyWithConfig(offset, data, DefaultDataPlaneConfig())
}

func BuildWriteRequestBodyWithConfig(offset uint64, data []byte, config DataPlaneConfig) []byte {
	compress, payload, err := encodeDataPlanePayloadForVersion(
		data,
		compact.VersionV1,
		config,
		0,
	)
	if err != nil {
		compress, payload = CompressRaw, bytes.Clone(data)
	}
	body := make([]byte, WriteBodyHeaderSize+len(payload))
	binary.BigEndian.PutUint64(body[0:8], offset)
	binary.BigEndian.PutUint32(body[8:12], uint32(len(data)))
	body[12] = compress
	copy(body[13:], payload)
	return body
}
