package proto

import (
	"bytes"
	"encoding/binary"
	"testing"

	"yumedisk/compact"
)

func TestBuildReadResponseBodyUsesSolidByteBlock(t *testing.T) {
	data := bytes.Repeat([]byte{0xCC}, 2048)

	body := BuildReadResponseBody(data)
	if body[0] != CompressSolidByte {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[0], CompressSolidByte)
	}
	if len(body) != 2 || body[1] != 0xCC {
		t.Fatalf("unexpected solid-byte payload: %v", body)
	}

	decoded, err := ParseReadResponseBody(body, uint32(len(data)))
	if err != nil {
		t.Fatalf("decode solid-byte payload: %v", err)
	}
	if !bytes.Equal(decoded, data) {
		t.Fatalf("decoded solid-byte payload mismatch")
	}
}

func TestBuildReadResponseBodyUsesZstdLevelOne(t *testing.T) {
	data := bytes.Repeat([]byte("ABCD"), 600)

	body := BuildReadResponseBody(data)
	if body[0] != compact.CodecZstd1 {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[0], compact.CodecZstd1)
	}

	decoded, err := ParseReadResponseBody(body, uint32(len(data)))
	if err != nil {
		t.Fatalf("decode zstd-1 payload: %v", err)
	}
	if !bytes.Equal(decoded, data) {
		t.Fatalf("decoded zstd-1 payload mismatch")
	}
}

func TestBuildReadResponseBodyUsesZstdLevelThree(t *testing.T) {
	data := bytes.Repeat([]byte("ABCDEFGH"), 1024)

	body := BuildReadResponseBody(data)
	if body[0] != compact.CodecZstd3 {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[0], compact.CodecZstd3)
	}

	decoded, err := ParseReadResponseBody(body, uint32(len(data)))
	if err != nil {
		t.Fatalf("decode zstd-3 payload: %v", err)
	}
	if !bytes.Equal(decoded, data) {
		t.Fatalf("decoded zstd-3 payload mismatch")
	}
}

func TestBuildReadResponseBodyFallsBackToRawWhenCompressionIsNotBeneficial(t *testing.T) {
	data := incompressibleTestData(2048)

	body := BuildReadResponseBody(data)
	if body[0] != CompressRaw {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[0], CompressRaw)
	}

	decoded, err := ParseReadResponseBody(body, uint32(len(data)))
	if err != nil {
		t.Fatalf("decode raw payload: %v", err)
	}
	if !bytes.Equal(decoded, data) {
		t.Fatalf("decoded raw payload mismatch")
	}
}

func TestBuildWriteRequestBodyAndParseReadWriteBodyRoundTripZstd(t *testing.T) {
	data := bytes.Repeat([]byte("ABCDEFGH"), 1024)

	body := BuildWriteRequestBody(4096, data)
	if body[12] != compact.CodecZstd3 {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[12], compact.CodecZstd3)
	}

	offset, length, decoded, err := ParseReadWriteBody(body)
	if err != nil {
		t.Fatalf("parse compressed write body: %v", err)
	}
	if offset != 4096 {
		t.Fatalf("unexpected offset: got=%d want=%d", offset, 4096)
	}
	if length != uint32(len(data)) {
		t.Fatalf("unexpected length: got=%d want=%d", length, len(data))
	}
	if !bytes.Equal(decoded, data) {
		t.Fatalf("decoded write payload mismatch")
	}
}

func TestBuildReadResponseBodyWithConfigDisablesZstd(t *testing.T) {
	data := bytes.Repeat([]byte("ABCDEFGH"), 1024)

	body := BuildReadResponseBodyWithConfig(data, DataPlaneConfig{CompressionEnabled: false})
	if body[0] != CompressRaw {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[0], CompressRaw)
	}
	if !bytes.Equal(body[1:], data) {
		t.Fatalf("unexpected raw payload")
	}
}

func TestBuildWriteRequestBodyWithConfigKeepsSolidByteWhenCompressionDisabled(t *testing.T) {
	data := bytes.Repeat([]byte{0xCC}, 2048)

	body := BuildWriteRequestBodyWithConfig(4096, data, DataPlaneConfig{CompressionEnabled: false})
	if body[12] != CompressSolidByte {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[12], CompressSolidByte)
	}
	if len(body[13:]) != 1 || body[13] != 0xCC {
		t.Fatalf("unexpected solid-byte payload: %v", body[13:])
	}
}

func TestParseReadResponseBodyRejectsUnknownCompressCode(t *testing.T) {
	if _, err := ParseReadResponseBody([]byte{9, 'D', 'A', 'T', 'A'}, 4); err != ErrSessionBody {
		t.Fatalf("expected unknown code to fail with ErrSessionBody, got %v", err)
	}
}

func TestParseReadResponseBodyRejectsBadSolidByteLength(t *testing.T) {
	if _, err := ParseReadResponseBody([]byte{CompressSolidByte, 'A', 'B'}, 4); err != ErrSessionBody {
		t.Fatalf("expected bad solid-byte length to fail with ErrSessionBody, got %v", err)
	}
}

func TestParseReadResponseBodyRejectsBadZstdPayload(t *testing.T) {
	if _, err := ParseReadResponseBody([]byte{compact.CodecZstd1, 1, 2, 3, 4}, 4); err != ErrSessionBody {
		t.Fatalf("expected bad zstd payload to fail with ErrSessionBody, got %v", err)
	}
}

func TestParseReadResponseBodyRejectsDecodedLengthMismatch(t *testing.T) {
	data := bytes.Repeat([]byte("ABCD"), 600)
	body := BuildReadResponseBody(data)
	if body[0] != compact.CodecZstd1 {
		t.Fatalf("unexpected compress code: got=%d want=%d", body[0], compact.CodecZstd1)
	}

	if _, err := ParseReadResponseBody(body, uint32(len(data)+64)); err != ErrSessionBody {
		t.Fatalf("expected length mismatch to fail with ErrSessionBody, got %v", err)
	}
}

func incompressibleTestData(length int) []byte {
	state := uint64(0x9E3779B97F4A7C15)
	output := make([]byte, 0, length)
	for range length {
		state ^= state << 7
		state ^= state >> 9
		state *= 0xA24BAED4963EE407
		output = append(output, byte(state))
	}
	return output
}

func TestVersionZeroUsesNativeRawAndSolid(t *testing.T) {
	data := bytes.Repeat([]byte("ABCDEFGH"), 1024)
	body, err := BuildReadResponseBodyForVersion(data, compact.VersionRaw, DefaultDataPlaneConfig(), 0)
	if err != nil {
		t.Fatalf("build v0 body: %v", err)
	}
	if body[0] != CompressRaw {
		t.Fatalf("v0 compressible code = %d, want raw", body[0])
	}

	solid := bytes.Repeat([]byte{0xCC}, 4096)
	body, err = BuildReadResponseBodyForVersion(solid, compact.VersionRaw, DefaultDataPlaneConfig(), 0)
	if err != nil {
		t.Fatalf("build v0 solid body: %v", err)
	}
	if body[0] != CompressSolidByte {
		t.Fatalf("v0 solid code = %d, want solid", body[0])
	}

	writeBody := make([]byte, WriteBodyHeaderSize+len(data))
	binary.BigEndian.PutUint64(writeBody[0:8], 0)
	binary.BigEndian.PutUint32(writeBody[8:12], uint32(len(data)))
	writeBody[12] = compact.CodecZstd1
	if _, _, _, err := ParseReadWriteBodyForVersion(writeBody, compact.VersionRaw); err == nil {
		t.Fatal("v0 must reject zstd-1")
	}
}

func TestVersionThreeRoundTripsReadAndWrite(t *testing.T) {
	// text|audio-low|32768 在冻结表三列都是 zstd-1，估计器取哪一列都成立。
	data := bytes.Repeat([]byte("the quick brown fox jumps over the lazy dog\n"), 200)

	body, err := BuildReadResponseBodyForVersion(data, compact.VersionV3, DefaultDataPlaneConfig(), 0)
	if err != nil {
		t.Fatalf("build v3 read body: %v", err)
	}
	if body[0] == CompressRaw || body[0] == CompressSolidByte {
		t.Fatalf("v3 read code = %d, want a compressed code", body[0])
	}
	decoded, err := ParseReadResponseBodyForVersion(body, uint32(len(data)), compact.VersionV3)
	if err != nil || !bytes.Equal(decoded, data) {
		t.Fatalf("v3 read roundtrip failed: %v", err)
	}

	compress, payload, err := encodeDataPlanePayloadForVersion(
		data,
		compact.VersionV3,
		DefaultDataPlaneConfig(),
		0,
	)
	if err != nil {
		t.Fatalf("encode v3 write payload: %v", err)
	}
	writeBody := make([]byte, WriteBodyHeaderSize+len(payload))
	binary.BigEndian.PutUint64(writeBody[0:8], 4096)
	binary.BigEndian.PutUint32(writeBody[8:12], uint32(len(data)))
	writeBody[12] = compress
	copy(writeBody[13:], payload)
	offset, length, parsed, err := ParseReadWriteBodyForVersion(writeBody, compact.VersionV3)
	if err != nil {
		t.Fatalf("parse v3 write body: %v", err)
	}
	if offset != 4096 || length != uint32(len(data)) || !bytes.Equal(parsed, data) {
		t.Fatalf("v3 write roundtrip mismatch: offset=%d length=%d", offset, length)
	}
}

func TestUnknownVersionRejectedEvenOnGlobalCodes(t *testing.T) {
	for _, code := range []byte{CompressRaw, CompressSolidByte} {
		if _, err := ParseReadResponseBodyForVersion([]byte{code, 42}, 1, 0xffff); err != ErrSessionBody {
			t.Fatalf("code %d: %v", code, err)
		}
	}
}

func TestPooledEncodingMatchesCompact(t *testing.T) {
	almostSolid := bytes.Repeat([]byte{0x42}, 65536)
	almostSolid[len(almostSolid)-1] = 0
	for _, v := range compact.SupportedVersions() {
		codec, err := compact.NewContext(v)
		if err != nil {
			t.Fatal(err)
		}
		defer codec.Close()
		for _, data := range [][]byte{nil, {0}, almostSolid, incompressibleTestData(4096), incompressibleTestData(65536), bytes.Repeat([]byte("disk"), 1024)} {
			for _, gbps := range []float64{0, 1} {
				wantCode, want, err := codec.EncodeAt(data, gbps)
				if err != nil {
					t.Fatal(err)
				}
				code, got, err := encodeDataPlanePayloadForVersion(data, v, DefaultDataPlaneConfig(), gbps)
				if err != nil || code != wantCode || !bytes.Equal(got, want) {
					t.Fatalf("v%d len=%d gbps=%g code=%d want=%d err=%v", v, len(data), gbps, code, wantCode, err)
				}
			}
		}
	}
}
