package compact

import (
	"bytes"
	"io"

	"github.com/klauspost/compress/zstd"
)

// Encoder 复用 zstd 上下文。单线程使用。
type Encoder struct {
	zstdEncoders map[int]*zstd.Encoder
	// zstdDecoder 是流式解码器：每次解码先 Reset 再按 expectedLen 限量读取，
	// 内存和窗口上限都固定为 MaxRawBytes，避免帧内声明的大输出先被全量解压。
	zstdDecoder *zstd.Decoder
}

// NewEncoder 创建可复用的编解码上下文。
func NewEncoder() (*Encoder, error) {
	decoder, err := zstd.NewReader(nil,
		zstd.WithDecoderConcurrency(1),
		// 关闭 Reset 对 bytes.Buffer/bytes.Reader 的同步全量解码捷径，
		// 保证 decodeZstd 的 LimitReader 真正限制解压输出。
		zstd.WithDecodeBuffersBelow(0),
		zstd.WithDecoderMaxMemory(uint64(MaxRawBytes)),
		zstd.WithDecoderMaxWindow(uint64(MaxRawBytes)),
	)
	if err != nil {
		return nil, newError(KindEncoderUnavailable, "create zstd decoder: %v", err)
	}
	return &Encoder{
		zstdEncoders: make(map[int]*zstd.Encoder, 3),
		zstdDecoder:  decoder,
	}, nil
}

// Close 释放底层上下文。
func (e *Encoder) Close() {
	for _, encoder := range e.zstdEncoders {
		_ = encoder.Close()
	}
	if e.zstdDecoder != nil {
		e.zstdDecoder.Close()
	}
}

func (e *Encoder) zstdEncoder(level int) (*zstd.Encoder, error) {
	if encoder, ok := e.zstdEncoders[level]; ok {
		return encoder, nil
	}
	encoder, err := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.EncoderLevelFromZstd(level)))
	if err != nil {
		return nil, newError(KindEncoderUnavailable, "create zstd encoder: %v", err)
	}
	e.zstdEncoders[level] = encoder
	return encoder, nil
}

// Encode 按指定压缩码编码，不应用收益阈值，也不自动回退。
func (e *Encoder) Encode(code byte, input []byte) ([]byte, error) {
	if len(input) > MaxRawBytes {
		return nil, newError(KindRawTooLarge, "raw payload is %d bytes, limit is %d", len(input), MaxRawBytes)
	}

	var body []byte
	switch code {
	case CodecRaw:
		body = append([]byte(nil), input...)
	case CodecZstd1:
		encoded, err := e.encodeZstd(1, input)
		if err != nil {
			return nil, err
		}
		body = encoded
	case CodecZstd3:
		encoded, err := e.encodeZstd(3, input)
		if err != nil {
			return nil, err
		}
		body = encoded
	case CodecZstdHigh:
		encoded, err := e.encodeZstd(ZstdHighLevel, input)
		if err != nil {
			return nil, err
		}
		body = encoded
	case CodecDeltaU32Zstd1:
		transformed, err := DeltaU32(input)
		if err != nil {
			return nil, err
		}
		encoded, err := e.encodeZstd(1, transformed)
		if err != nil {
			return nil, err
		}
		body = encoded
	case CodecShuffle16Zstd1:
		transformed, err := Shuffle16(input)
		if err != nil {
			return nil, err
		}
		encoded, err := e.encodeZstd(1, transformed)
		if err != nil {
			return nil, err
		}
		body = encoded
	case CodecSolidByte:
		if len(input) == 0 {
			return nil, newError(KindEmptyInput, "empty input cannot be encoded as solid-byte")
		}
		first := input[0]
		for _, value := range input[1:] {
			if value != first {
				return nil, newError(KindNotSolidByte, "input is not a single repeated byte")
			}
		}
		body = []byte{first}
	default:
		return nil, newError(KindUnknownCodec, "unknown compression code %d", code)
	}

	if len(body) > MaxRawBytes {
		return nil, newError(KindBodyTooLarge, "encoded body is %d bytes, limit is %d", len(body), MaxRawBytes)
	}
	return body, nil
}

func (e *Encoder) encodeZstd(level int, input []byte) ([]byte, error) {
	encoder, err := e.zstdEncoder(level)
	if err != nil {
		return nil, err
	}
	return encoder.EncodeAll(input, nil), nil
}

// EncodeWithFallback 编码指定压缩码；没有达到最小收益时回退到 raw。
func (e *Encoder) EncodeWithFallback(code byte, input []byte) ([]byte, error) {
	if len(input) > MaxRawBytes {
		return nil, newError(KindRawTooLarge, "raw payload is %d bytes, limit is %d", len(input), MaxRawBytes)
	}
	if code == CodecRaw || code == CodecSolidByte {
		return e.Encode(code, input)
	}
	body, err := e.Encode(code, input)
	if err != nil {
		if KindOf(err) == KindBodyTooLarge {
			return e.Encode(CodecRaw, input)
		}
		return nil, err
	}
	if !MeetsSavingsFloor(len(input), len(body)) {
		return e.Encode(CodecRaw, input)
	}
	return body, nil
}

// Decode 解码一帧数据面载荷。
func (e *Encoder) Decode(code byte, body []byte, expectedLen int) ([]byte, error) {
	if expectedLen <= 0 || expectedLen > MaxRawBytes {
		return nil, newError(KindInvalidExpectedLength, "invalid expected length %d", expectedLen)
	}
	if len(body) > MaxRawBytes {
		return nil, newError(KindBodyTooLarge, "encoded body is %d bytes, limit is %d", len(body), MaxRawBytes)
	}

	switch code {
	case CodecRaw:
		if len(body) != expectedLen {
			return nil, newError(KindLengthMismatch, "decoded length is %d, expected %d", len(body), expectedLen)
		}
		return append([]byte(nil), body...), nil
	case CodecZstd1, CodecZstd3, CodecZstdHigh:
		return e.decodeZstd(body, expectedLen)
	case CodecDeltaU32Zstd1:
		decoded, err := e.decodeZstd(body, expectedLen)
		if err != nil {
			return nil, err
		}
		return UndeltaU32(decoded)
	case CodecShuffle16Zstd1:
		decoded, err := e.decodeZstd(body, expectedLen)
		if err != nil {
			return nil, err
		}
		return Unshuffle16(decoded)
	case CodecSolidByte:
		if len(body) != 1 {
			return nil, newError(KindTruncatedBody, "body needs 1 byte, got %d", len(body))
		}
		return bytes.Repeat(body, expectedLen), nil
	default:
		return nil, newError(KindUnknownCodec, "unknown compression code %d", code)
	}
}

func (e *Encoder) decodeZstd(body []byte, expectedLen int) ([]byte, error) {
	if len(body) == 0 {
		return nil, newError(KindDecompressFailed, "empty zstd body")
	}
	frameLen, ok := zstdFrameLen(body)
	if !ok {
		return nil, newError(KindDecompressFailed, "invalid zstd frame")
	}
	if frameLen != len(body) {
		return nil, newError(KindTrailingBytes, "compressed stream has %d trailing bytes", len(body)-frameLen)
	}
	if err := e.zstdDecoder.Reset(bytes.NewReader(body)); err != nil {
		return nil, newError(KindDecompressFailed, "zstd reset: %v", err)
	}
	decoded, err := io.ReadAll(io.LimitReader(e.zstdDecoder, int64(expectedLen)+1))
	if err != nil {
		return nil, newError(KindDecompressFailed, "zstd decode: %v", err)
	}
	if len(decoded) > expectedLen {
		return nil, newError(KindOutputTooLarge, "decoded output exceeds %d bytes", expectedLen)
	}
	if len(decoded) != expectedLen {
		return nil, newError(KindLengthMismatch, "decoded length is %d, expected %d", len(decoded), expectedLen)
	}
	return decoded, nil
}
