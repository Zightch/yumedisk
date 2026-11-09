package compact

import (
	"bytes"
	"testing"
)

func TestContextV2RoundTripsEveryPayloadShape(t *testing.T) {
	context, err := NewContext(VersionV2)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()

	inputs := [][]byte{
		{},
		bytesOf(7, 8192),
		counterBytes(32768),
		pcmBytes(61440),
		textBytes(4096),
		xorshiftBytes(61440, 0x5eed5eed),
	}
	for _, input := range inputs {
		code, body, err := context.Encode(input)
		if err != nil {
			t.Fatalf("encode %d bytes: %v", len(input), err)
		}
		if bytes.Equal(body, input) && code != CodecRaw && code != CodecSolidByte {
			t.Fatalf("non-raw code %d returned the raw body", code)
		}
		if len(input) == 0 {
			continue
		}
		decoded, err := context.Decode(code, body, len(input))
		if err != nil {
			t.Fatalf("decode code %d: %v", code, err)
		}
		if !bytes.Equal(decoded, input) {
			t.Fatalf("roundtrip mismatch for %d bytes, code %d", len(input), code)
		}
	}
}

func u16Ramp(length int) []byte {
	output := make([]byte, length)
	for index := 0; index+1 < length; index += 2 {
		value := uint16(index / 2)
		output[index] = byte(value)
		output[index+1] = byte(value >> 8)
	}
	return output
}

func TestContextV2RejectsVersionOneCodes(t *testing.T) {
	context, err := NewContext(VersionV2)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()
	if _, err := context.Decode(CodecChunkedFlate, []byte{1, 2, 3}, 4096); err == nil {
		t.Fatal("version 2 should reject chunked-flate")
	}
}

func TestContextV1RejectsVersionTwoCodes(t *testing.T) {
	context, err := NewContext(VersionV1)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()
	for _, code := range []byte{CodecDeltaU32Zstd1, CodecShuffle16Zstd1, CodecZstdHigh} {
		if _, err := context.Decode(code, []byte{1, 2, 3}, 4096); err == nil {
			t.Fatalf("version 1 should reject code %d", code)
		}
	}
}

func TestTransformCodecsRoundTrip(t *testing.T) {
	encoder, err := NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()
	cases := []struct {
		code  byte
		input []byte
	}{
		{CodecDeltaU32Zstd1, counterBytes(32768)},
		{CodecDeltaU32Zstd1, counterBytes(61440)},
		{CodecShuffle16Zstd1, u16Ramp(61440)},
	}
	for _, item := range cases {
		code, input := item.code, item.input
		{
			body, err := encoder.Encode(code, input)
			if err != nil {
				t.Fatalf("encode code %d: %v", code, err)
			}
			decoded, err := encoder.Decode(code, body, len(input))
			if err != nil {
				t.Fatalf("decode code %d: %v", code, err)
			}
			if !bytes.Equal(decoded, input) {
				t.Fatalf("transform roundtrip mismatch code %d", code)
			}
		}
	}
}
