package compact

const (
	// CodecRaw 不压缩，body 就是原始字节。
	CodecRaw byte = 0
	// CodecZstd1 是 zstd level 1。
	CodecZstd1 byte = 1
	// CodecZstd3 是 zstd level 3。
	CodecZstd3 byte = 2
	// CodecZstdHigh 是 zstd level 10。
	CodecZstdHigh byte = 3
	// CodecChunkedFlate 是分块 raw deflate。
	CodecChunkedFlate byte = 4
	// CodecDeltaU32Zstd1 是 u32 差分后再 zstd-1，只在版本 2/3 使用。
	CodecDeltaU32Zstd1 byte = 5
	// CodecShuffle16Zstd1 是 16 位字节平面重排后再 zstd-1，只在版本 2/3 使用。
	CodecShuffle16Zstd1 byte = 6
	// CodecSolidByte 表示所有字节相同，body 只有一个字节。
	CodecSolidByte byte = 255
)

const (
	MaxRawBytes            = 60 * 1024
	MinSavingsBytes        = 64
	MinSavingsPercent      = 5
	ChunkedFlateVersion    = 1
	ChunkedFlate4K         = 4 * 1024
	ChunkedFlate8K         = 8 * 1024
	ChunkedFlateHeaderSize = 5
	ChunkedChunkHeaderSize = 3
	ChunkFlagStored        = 0x01
	ZstdHighLevel          = 10
)

// MinimumSavings 复现现有协议的最小收益规则：max(64 B, 原始长度的 5%)。
func MinimumSavings(rawLen int) int {
	percent := divCeil(rawLen*MinSavingsPercent, 100)
	if percent < MinSavingsBytes {
		return MinSavingsBytes
	}
	return percent
}

// MeetsSavingsFloor 判断压缩后是否满足最小收益要求。
func MeetsSavingsFloor(rawLen, encodedLen int) bool {
	saved := rawLen - encodedLen
	return saved >= MinimumSavings(rawLen)
}

func divCeil(value, divisor int) int {
	return (value + divisor - 1) / divisor
}

// ValidChunkSize 判断块大小是否受支持。
func ValidChunkSize(size int) bool {
	return size == ChunkedFlate4K || size == ChunkedFlate8K
}

// CodecLabel 返回压缩码的稳定名称。
func CodecLabel(code byte) string {
	switch code {
	case CodecRaw:
		return "raw"
	case CodecZstd1:
		return "zstd-1"
	case CodecZstd3:
		return "zstd-3"
	case CodecZstdHigh:
		return "zstd-high"
	case CodecChunkedFlate:
		return "chunked-flate"
	case CodecDeltaU32Zstd1:
		return "delta-u32+zstd-1"
	case CodecShuffle16Zstd1:
		return "shuffle16+zstd-1"
	case CodecSolidByte:
		return "solid-byte"
	default:
		return ""
	}
}
