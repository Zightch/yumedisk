package compact

import (
	"bytes"
	"testing"
)

func TestSupportedVersions(t *testing.T) {
	versions := SupportedVersions()
	if len(versions) != 3 || versions[0] != VersionV1 || versions[1] != VersionV2 || versions[2] != VersionV3 {
		t.Fatalf("supported versions = %v, want [1 2 3]", versions)
	}
}

func TestValidateVersions(t *testing.T) {
	valid := [][]uint16{{0}, {0, 1}, {0, 1, 2, 3}}
	for _, versions := range valid {
		if !ValidateVersions(versions) {
			t.Fatalf("versions %v should be valid", versions)
		}
	}
	invalid := [][]uint16{
		nil,
		{},
		{1},
		{1, 0},
		{0, 0},
		{0, 2, 1},
	}
	for _, versions := range invalid {
		if ValidateVersions(versions) {
			t.Fatalf("versions %v should be invalid", versions)
		}
	}
}

func TestHighestCommon(t *testing.T) {
	cases := []struct {
		client, server []uint16
		want           uint16
		found          bool
	}{
		{[]uint16{0, 1, 2, 3}, []uint16{0, 2, 3, 4}, 3, true},
		{[]uint16{0, 1}, []uint16{0, 2}, 0, false},
		{[]uint16{0}, []uint16{0}, 0, false},
		{[]uint16{0, 1, 2}, []uint16{0}, 0, false},
		{[]uint16{0}, []uint16{0, 2, 3, 4}, 0, false},
	}
	for _, item := range cases {
		got, found := HighestCommon(item.client, item.server)
		if got != item.want || found != item.found {
			t.Fatalf("HighestCommon(%v, %v) = %d,%v, want %d,%v",
				item.client, item.server, got, found, item.want, item.found)
		}
	}
}

func TestContextRejectsRawVersion(t *testing.T) {
	if _, err := NewContext(VersionRaw); err == nil {
		t.Fatal("version 0 must stay native on the endpoint")
	}
}

func TestContextVersionV1(t *testing.T) {
	context, err := NewContext(VersionV1)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()

	small := bytes.Repeat([]byte("ABCDEFGH"), 256)
	code, body, err := context.Encode(small)
	if err != nil {
		t.Fatal(err)
	}
	if code != CodecZstd1 {
		t.Fatalf("2 KiB code = %d, want zstd-1", code)
	}
	decoded, err := context.Decode(code, body, len(small))
	if err != nil || !bytes.Equal(decoded, small) {
		t.Fatalf("2 KiB roundtrip failed: %v", err)
	}

	large := bytes.Repeat([]byte("ABCDEFGH"), 1024)
	code, body, err = context.Encode(large)
	if err != nil {
		t.Fatal(err)
	}
	if code != CodecZstd3 {
		t.Fatalf("8 KiB code = %d, want zstd-3", code)
	}
	decoded, err = context.Decode(code, body, len(large))
	if err != nil || !bytes.Equal(decoded, large) {
		t.Fatalf("8 KiB roundtrip failed: %v", err)
	}
	if _, err := context.Decode(3, []byte{0}, len(large)); err == nil {
		t.Fatal("version 1 must reject code 3")
	}
}

func TestContextRejectsUnsupportedVersion(t *testing.T) {
	if _, err := NewContext(4); err == nil {
		t.Fatal("version 4 should not be supported")
	}
}

func TestContextVersionV3KeepsCompressingSmallWindowsAtHighBandwidth(t *testing.T) {
	// sparse|table-cold|4096 在 1 Gbps 列是 zstd-1；v2 的 4 KiB raw 逃生口
	// 会直接发 raw，v3 没有这个逃生口，继续按表选码。
	input := make([]byte, 4096)
	for index := 0; index+4 <= 2048; index += 4 {
		value := uint32((index / 64) * 64)
		input[index] = byte(value)
		input[index+1] = byte(value >> 8)
		input[index+2] = byte(value >> 16)
		input[index+3] = byte(value >> 24)
	}

	v2, err := NewContext(VersionV2)
	if err != nil {
		t.Fatal(err)
	}
	defer v2.Close()
	if code, _, err := v2.EncodeAt(input, 1.0); err != nil || code != CodecRaw {
		t.Fatalf("v2 4K code = %d, err = %v, want raw", code, err)
	}

	v3, err := NewContext(VersionV3)
	if err != nil {
		t.Fatal(err)
	}
	defer v3.Close()
	code, body, err := v3.EncodeAt(input, 1.0)
	if err != nil {
		t.Fatal(err)
	}
	if code == CodecRaw || len(body) >= len(input) {
		t.Fatalf("v3 4K code = %d body = %d, want compressed", code, len(body))
	}
	decoded, err := v3.Decode(code, body, len(input))
	if err != nil || !bytes.Equal(decoded, input) {
		t.Fatalf("v3 4K roundtrip failed: %v", err)
	}
}

func TestContextVersionV3Roundtrip(t *testing.T) {
	context, err := NewContext(VersionV3)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()
	inputs := [][]byte{
		bytes.Repeat([]byte{9}, 8192),
		bytes.Repeat([]byte("2026-11-09 v3 trace text payload\n"), 300),
	}
	for _, input := range inputs {
		code, body, err := context.Encode(input)
		if err != nil {
			t.Fatal(err)
		}
		decoded, err := context.Decode(code, body, len(input))
		if err != nil || !bytes.Equal(decoded, input) {
			t.Fatalf("v3 roundtrip failed: %v", err)
		}
	}
}
