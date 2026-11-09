package compact

import (
	"bytes"
	"testing"
)

func TestSupportedVersions(t *testing.T) {
	versions := SupportedVersions()
	if len(versions) != 2 || versions[0] != VersionV1 || versions[1] != VersionV2 {
		t.Fatalf("supported versions = %v, want [1 2]", versions)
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
	if _, err := NewContext(3); err == nil {
		t.Fatal("version 3 should not be supported")
	}
}
