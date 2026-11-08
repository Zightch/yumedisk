package compact

import "bytes"

// 压缩组件版本。一个版本是一整套系统：码表、编解码、分类、策略和阈值。
// 版本 0 只有 raw/solid，版本 1 是当前按长度试 zstd 的线上基线。
const (
	VersionRaw uint16 = 0
	VersionV1  uint16 = 1

	MaxVersionCount = 64
)

// SupportedVersions 返回这个构建支持的 compact 版本。版本 2 定稿后才加入。
func SupportedVersions() []uint16 {
	return []uint16{VersionRaw, VersionV1}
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
	switch version {
	case VersionRaw, VersionV1:
	default:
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

// Encode 按版本策略选择压缩码；版本 0 只产生 raw/solid，版本 1 按长度试 zstd。
func (c *Context) Encode(input []byte) (byte, []byte, error) {
	if len(input) == 0 {
		return CodecRaw, nil, nil
	}
	if isSolidByte(input) {
		return CodecSolidByte, []byte{input[0]}, nil
	}
	if c.version == VersionRaw {
		return CodecRaw, bytes.Clone(input), nil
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

// Decode 只接受当前版本声明的码；版本 0 拒绝 1/2/3/4。
func (c *Context) Decode(code byte, body []byte, expectedLen int) ([]byte, error) {
	if c.version == VersionRaw {
		if code != CodecRaw && code != CodecSolidByte {
			return nil, newError(KindUnknownCodec, "compact version 0 does not allow code %d", code)
		}
	} else {
		switch code {
		case CodecRaw, CodecZstd1, CodecZstd3, CodecSolidByte:
		default:
			return nil, newError(KindUnknownCodec, "compact version 1 does not allow code %d", code)
		}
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
