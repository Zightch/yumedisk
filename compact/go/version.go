package compact

import (
	"bytes"
	"slices"
	"strings"
)

// 压缩组件版本。版本 1 是当前按长度试 zstd 的线上基线；版本 2 是 cache 关的
// 套件，版本 3 是 cache 开的套件。
//
// 版本 2 和 3 的解码完全等价，线上 body 格式相同；两版唯一的差异是发送端是否
// 应用 4 KiB raw 策略。协商号 2、3 必须保留：仍宣告这些版本的旧端点依赖它们。
// 删除协商号会让这些端点协商失败，属于协议升级，必须单独进行，不能随实现合并
// 一起做。
//
// 版本 0 是端点原生的 raw/solid 基线，compact 不提供它的 Context；
// VersionRaw 只用于版本集协商。
const (
	versionV2RawGbpsThreshold = staticGbpsOne

	VersionRaw uint16 = 0
	VersionV1  uint16 = 1
	VersionV2  uint16 = 2
	VersionV3  uint16 = 3

	MaxVersionCount = 64
)

// SupportedVersions 返回 compact 实现的版本。版本 0 由端点原生实现，不在这里。
func SupportedVersions() []uint16 {
	return []uint16{VersionV1, VersionV2, VersionV3}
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
// 同一版本内可串行复用，不允许并发访问。
type Context struct {
	version uint16
	encoder *Encoder
}

func NewContext(version uint16) (*Context, error) {
	if !slices.Contains(SupportedVersions(), version) {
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

// Encode 按版本策略选择压缩码。版本 1 按长度试 zstd；版本 2/3 用冻结静态表
// 和特征档，必要时先做 delta-u32 / shuffle16 变换。
func (c *Context) Encode(input []byte) (byte, []byte, error) {
	return c.EncodeAt(input, 0)
}

// EncodeAt 允许发送端传入带宽估计（Gbps）；0 表示未知，版本 2/3 用兜底列。
// 版本 2 和 3 只有 raw_escape 一个参数不同，解码路径完全一致。
func (c *Context) EncodeAt(input []byte, gbps float64) (byte, []byte, error) {
	if IsSolidByte(input) {
		return CodecSolidByte, []byte{input[0]}, nil
	}
	return c.EncodeMixedAt(input, gbps)
}

// EncodeMixedAt skips the solid check for endpoints that handle solid bytes
// before borrowing a context. Use EncodeAt for unclassified input.
func (c *Context) EncodeMixedAt(input []byte, gbps float64) (byte, []byte, error) {
	if len(input) == 0 {
		return CodecRaw, nil, nil
	}
	switch c.version {
	case VersionV2:
		return c.encodeStaticTable(input, gbps, true)
	case VersionV3:
		return c.encodeStaticTable(input, gbps, false)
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

// encodeStaticTable 是版本 2/3 的共同实现。
//
// rawEscape 为 true 时启用 cache 关的 4 KiB raw 策略（版本 2）；为 false 时
// 由缓存吸收延迟，完全按冻结静态表选码（版本 3）。两版解码等价，差异只在
// 发送端，所以协商号 2、3 都必须保留；删除协商号属于协议升级，需单独进行。
func (c *Context) encodeStaticTable(input []byte, gbps float64, rawEscape bool) (byte, []byte, error) {
	// cache 关的延迟保护：高带宽链路上 4 KiB 窗口直接发 raw，把压缩留给
	// 32/64 KiB 块。阈值与静态表 1 Gbps 列的边界（0.3162）对齐，避免
	// 0.3–1 Gbps 的实测速率落进“快链路列但规则不触发”的夹缝。
	// 空载荷和全同字节仍走全局的 raw/solid。
	if rawEscape && gbps >= versionV2RawGbpsThreshold && len(input) <= 8192 {
		return CodecRaw, bytes.Clone(input), nil
	}
	features := Analyze(input)
	payload := classifyMixed(input, &features)
	feature := ClassifyFeature(features)
	// 数据面一次只看一个窗口，没有 B_hat；用最小最大后悔列。
	code := StaticCode(payload, feature, len(input), gbps)
	if code == CodecSolidByte {
		return CodecSolidByte, []byte{input[0]}, nil
	}
	// 变换候选先于 raw 兜底：表按“zstd 级别”选的 raw 并不代表
	// delta-u32/shuffle16 也不划算（表窗口上差几个数量级）。
	transform := byte(0)
	switch {
	case strings.HasPrefix(string(feature), "table-"):
		transform = CodecDeltaU32Zstd1
	case strings.HasPrefix(string(feature), "audio-"):
		transform = CodecShuffle16Zstd1
	}
	if transform != 0 {
		body, err := c.encoder.EncodeWithFallback(transform, input)
		if err == nil && len(body) < len(input) {
			return transform, body, nil
		}
	}
	if code == CodecRaw {
		return CodecRaw, bytes.Clone(input), nil
	}
	body, err := c.encoder.EncodeWithFallback(code, input)
	if err != nil || len(body) == len(input) {
		return CodecRaw, append([]byte(nil), input...), nil
	}
	return code, body, nil
}

// Decode 只接受该版本声明的码。版本 1 是 0/1/2/255，版本 2/3 另加 3/5/6。
func (c *Context) Decode(code byte, body []byte, expectedLen int) ([]byte, error) {
	allowed := code == CodecRaw || code == CodecZstd1 || code == CodecZstd3 || code == CodecSolidByte
	if c.version == VersionV2 || c.version == VersionV3 {
		allowed = allowed || code == CodecZstdHigh || code == CodecDeltaU32Zstd1 || code == CodecShuffle16Zstd1
	}
	if !allowed {
		return nil, newError(KindUnknownCodec, "version %d does not allow code %d", c.version, code)
	}
	return c.encoder.Decode(code, body, expectedLen)
}

// IsSolidByte reports whether a nonempty payload can use the global solid code.
func IsSolidByte(input []byte) bool {
	if len(input) == 0 {
		return false
	}
	first := input[0]
	for _, value := range input[1:] {
		if value != first {
			return false
		}
	}
	return true
}
