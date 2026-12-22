package proto

import (
	"bytes"
	"encoding/binary"
	"sync"

	"yumedisk/compact"
)

const (
	MaxDataPlaneRawBytes uint32 = compact.MaxRawBytes
	CompressSolidByte           = compact.CodecSolidByte
)

type DataPlaneConfig struct {
	CompressionEnabled bool
}

func DefaultDataPlaneConfig() DataPlaneConfig {
	return DataPlaneConfig{CompressionEnabled: true}
}

// Each pool holds only contexts for the negotiated version. The map is
// immutable after initialization; raw/solid payloads never borrow a context.
var compactPools = func() map[uint16]*sync.Pool {
	pools := make(map[uint16]*sync.Pool)
	for _, v := range compact.SupportedVersions() {
		pools[v] = new(sync.Pool)
	}
	return pools
}()

func acquireCompact(pool *sync.Pool, version uint16) (*compact.Context, error) {
	if v := pool.Get(); v != nil {
		return v.(*compact.Context), nil
	}
	return compact.NewContext(version)
}

func encodeDataPlanePayloadForVersion(
	data []byte,
	version uint16,
	config DataPlaneConfig,
	gbps float64,
) (byte, []byte, error) {
	pool := compactPools[version]
	if pool == nil && version != compact.VersionRaw {
		return 0, nil, ErrSessionBody
	}
	if code, body, handled := encodeRawOrSolid(data); handled {
		return code, body, nil
	}
	if pool == nil || !config.CompressionEnabled {
		return CompressRaw, bytes.Clone(data), nil
	}
	codec, err := acquireCompact(pool, version)
	if err != nil {
		return CompressRaw, bytes.Clone(data), nil
	}
	defer pool.Put(codec)
	code, body, err := codec.EncodeMixedAt(data, gbps)
	if err != nil {
		return CompressRaw, bytes.Clone(data), nil
	}
	return code, body, nil
}

func encodeRawOrSolid(data []byte) (byte, []byte, bool) {
	if len(data) == 0 {
		return CompressRaw, nil, true
	}
	if compact.IsSolidByte(data) {
		return CompressSolidByte, []byte{data[0]}, true
	}
	return 0, nil, false
}

func decodeDataPlanePayloadForVersion(
	compress byte,
	payload []byte,
	expectedLength uint32,
	version uint16,
) ([]byte, error) {
	pool := compactPools[version]
	if pool == nil && version != compact.VersionRaw {
		return nil, ErrSessionBody
	}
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

	if pool == nil {
		return nil, ErrSessionBody
	}
	codec, err := acquireCompact(pool, version)
	if err != nil {
		return nil, ErrSessionBody
	}
	defer pool.Put(codec)
	decoded, err := codec.Decode(compress, payload, int(expectedLength))
	if err != nil {
		return nil, ErrSessionBody
	}
	return decoded, nil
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
