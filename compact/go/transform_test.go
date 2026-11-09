package compact

import (
	"bytes"
	"testing"
)

func TestDeltaU32RoundTrip(t *testing.T) {
	inputs := [][]byte{
		xorshiftBytes(4096, 0xfeedface),
		counterBytes(32768),
		{},
	}
	for _, input := range inputs {
		encoded, err := DeltaU32(input)
		if err != nil {
			t.Fatal(err)
		}
		decoded, err := UndeltaU32(encoded)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(decoded, input) {
			t.Fatalf("delta-u32 roundtrip mismatch for %d bytes", len(input))
		}
	}
}

func TestDeltaU32RejectsUnaligned(t *testing.T) {
	if _, err := DeltaU32([]byte{1, 2, 3}); err == nil {
		t.Fatal("expected error for 3 bytes")
	}
}

func TestDeltaU32FlattensCounters(t *testing.T) {
	counter := counterBytes(32 * 1024)
	flat, err := DeltaU32(counter)
	if err != nil {
		t.Fatal(err)
	}
	zeros := 0
	for _, value := range flat {
		if value == 0 {
			zeros++
		}
	}
	if zeros < len(flat)*3/4 {
		t.Fatalf("delta-u32 left only %d zeros of %d", zeros, len(flat))
	}
}

func TestDeltaU16RoundTrip(t *testing.T) {
	for _, input := range [][]byte{xorshiftBytes(61440, 0x1234), pcmBytes(32768), {}} {
		encoded, err := DeltaU16(input)
		if err != nil {
			t.Fatal(err)
		}
		decoded, err := UndeltaU16(encoded)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(decoded, input) {
			t.Fatalf("delta-u16 roundtrip mismatch for %d bytes", len(input))
		}
	}
}

func TestShuffle16RoundTrip(t *testing.T) {
	inputs := [][]byte{
		xorshiftBytes(61440, 0xcafebabe),
		pcmBytes(32768),
		{},
	}
	for _, input := range inputs {
		encoded, err := Shuffle16(input)
		if err != nil {
			t.Fatal(err)
		}
		decoded, err := Unshuffle16(encoded)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(decoded, input) {
			t.Fatalf("shuffle16 roundtrip mismatch for %d bytes", len(input))
		}
	}
}

func TestShuffle16RejectsOdd(t *testing.T) {
	if _, err := Shuffle16([]byte{1}); err == nil {
		t.Fatal("expected error for odd length")
	}
}
