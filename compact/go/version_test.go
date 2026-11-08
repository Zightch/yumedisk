package compact

import (
	"bytes"
	"testing"
)

func TestSupportedVersions(t *testing.T) {
	versions := SupportedVersions()
	if len(versions) != 2 || versions[0] != VersionRaw || versions[1] != VersionV1 {
		t.Fatalf("supported versions = %v, want [0 1]", versions)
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

func TestContextVersionRaw(t *testing.T) {
	context, err := NewContext(VersionRaw)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()

	code, body, err := context.Encode([]byte("hello"))
	if err != nil {
		t.Fatal(err)
	}
	if code != CodecRaw || !bytes.Equal(body, []byte("hello")) {
		t.Fatalf("raw encode = %d, %q", code, body)
	}

	solid := bytes.Repeat([]byte{0xCC}, 4096)
	code, body, err = context.Encode(solid)
	if err != nil {
		t.Fatal(err)
	}
	if code != CodecSolidByte || !bytes.Equal(body, []byte{0xCC}) {
		t.Fatalf("solid encode = %d, %q", code, body)
	}

	decoded, err := context.Decode(CodecSolidByte, []byte{0xCC}, len(solid))
	if err != nil || !bytes.Equal(decoded, solid) {
		t.Fatalf("solid decode failed: %v", err)
	}
	if _, err := context.Decode(CodecZstd1, []byte{1, 2, 3}, 4); err == nil {
		t.Fatal("version 0 must reject zstd-1")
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
}

func TestContextRejectsUnsupportedVersion(t *testing.T) {
	if _, err := NewContext(2); err == nil {
		t.Fatal("version 2 should not be supported")
	}
}
