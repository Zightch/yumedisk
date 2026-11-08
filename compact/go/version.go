package compact

import "bytes"

// 压缩组件版本。版本 1 是当前按长度试 zstd 的线上基线，版本 2 定稿后加入。
// 版本 0 是端点原生的 raw/solid 基线，compact 不提供它的 Context；
// VersionRaw 只用于版本集协商。
const (
	VersionRaw uint16 = 0
	VersionV1  uint16 = 1

	MaxVersionCount = 64
)

// SupportedVersions 返回 compact 实现的版本。版本 0 由端点原生实现，不在这里。
func SupportedVersions() []uint16 {
	return []uint16{VersionV1}
}

// ValidateVersions 校验一个版本集：非空、最多 64 个、升序去重、包含版本 0。
func ValidateVersions(versions []uint16) bool {
	if len(versions) == 0 || len(versions) > MaxVersionCount {
		return false
	}
	if versions[0] != VersionRaw {
		return false
	}
	for index := 1; index < len(versions); index++ {
		if versions[index] <= versions[index-1] {
			return false
		}
	}
	return true
}

// HighestCommon 返回两个集合里大于 0 的最大公共版本；没有则 found=false。
func HighestCommon(client, server []uint16) (uint16, bool) {
	best := uint16(0)
	found := false
	for _, clientVersion := range client {
		if clientVersion == VersionRaw {
			continue
		}
		for _, serverVersion := range server {
			if serverVersion != clientVersion {
				continue
			}
			if !found || clientVersion > best {
				best = clientVersion
				found = true
			}
			break
		}
	}
	return best, found
}

// Context 绑定一个 compact 版本的编码器和解码器。
// 一个 session 持有一个，不跨版本复用。
type Context struct {
	version uint16
	encoder *Encoder
}

func NewContext(version uint16) (*Context, error) {
	if version != VersionV1 {
		return nil, newError(KindUnsupportedVersion, "unsupported compact version %d", version)
	}
	encoder, err := NewEncoder()
	if err != nil {
		return nil, err
	}
	return &Context{version: version, encoder: encoder}, nil
}

func (c *Context) Version() uint16 {
	return c.version
}

func (c *Context) Close() {
	if c.encoder != nil {
		c.encoder.Close()
	}
}

// Encode 按版本策略选择压缩码；当前只实现版本 1 的按长度试 zstd。
func (c *Context) Encode(input []byte) (byte, []byte, error) {
	if len(input) == 0 {
		return CodecRaw, nil, nil
	}
	if isSolidByte(input) {
		return CodecSolidByte, []byte{input[0]}, nil
	}

	code := CodecRaw
	switch {
	case len(input) < 1024:
	case len(input) < 4096:
		code = CodecZstd1
	default:
		code = CodecZstd3
	}
	if code == CodecRaw {
		return CodecRaw, bytes.Clone(input), nil
	}
	body, err := c.encoder.EncodeWithFallback(code, input)
	if err != nil {
		return 0, nil, err
	}
	if len(body) == len(input) {
		return CodecRaw, body, nil
	}
	return code, body, nil
}

// Decode 只接受版本 1 声明的码；0/1/2/255。
func (c *Context) Decode(code byte, body []byte, expectedLen int) ([]byte, error) {
	switch code {
	case CodecRaw, CodecZstd1, CodecZstd3, CodecSolidByte:
	default:
		return nil, newError(KindUnknownCodec, "compact version 1 does not allow code %d", code)
	}
	return c.encoder.Decode(code, body, expectedLen)
}

func isSolidByte(input []byte) bool {
	first := input[0]
	for _, value := range input[1:] {
		if value != first {
			return false
		}
	}
	return true
}
