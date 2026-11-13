package compact

import (
	"errors"
	"fmt"
)

// ErrorKind 是稳定的错误类别，和 Rust 侧的 CompactError::kind_label 对应。
type ErrorKind string

const (
	KindRawTooLarge               ErrorKind = "raw_too_large"
	KindEmptyInput                ErrorKind = "empty_input"
	KindNotSolidByte              ErrorKind = "not_solid_byte"
	KindUnknownCodec              ErrorKind = "unknown_codec"
	KindBodyTooLarge              ErrorKind = "body_too_large"
	KindInvalidExpectedLength     ErrorKind = "invalid_expected_length"
	KindTruncatedBody             ErrorKind = "truncated_body"
	KindUnsupportedChunkedVersion ErrorKind = "unsupported_chunked_version"
	KindInvalidChunkSize          ErrorKind = "invalid_chunk_size"
	KindInvalidChunkCount         ErrorKind = "invalid_chunk_count"
	KindInvalidChunkFlags         ErrorKind = "invalid_chunk_flags"
	KindDecompressFailed          ErrorKind = "decompress_failed"
	KindLengthMismatch            ErrorKind = "length_mismatch"
	KindOutputTooLarge            ErrorKind = "output_too_large"
	KindTrailingBytes             ErrorKind = "trailing_bytes"
	KindEncoderUnavailable        ErrorKind = "encoder_unavailable"
	KindUnsupportedVersion        ErrorKind = "unsupported_version"
)

// Error 带类别，便于协议层和测试区分失败原因。
type Error struct {
	Kind    ErrorKind
	Message string
}

func (e *Error) Error() string {
	return e.Message
}

func newError(kind ErrorKind, format string, args ...any) *Error {
	return &Error{Kind: kind, Message: fmt.Sprintf(format, args...)}
}

// KindOf 返回错误类别；不是本包的 Error 时返回空字符串。
func KindOf(err error) ErrorKind {
	var target *Error
	if errors.As(err, &target) {
		return target.Kind
	}
	return ""
}
