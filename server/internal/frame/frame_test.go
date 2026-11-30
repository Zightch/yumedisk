package frame

import (
	"bytes"
	"errors"
	"testing"
)

func TestReadWriteRoundTrip(t *testing.T) {
	for _, size := range []int{1, 2, 255, 256, 65535, 65536, 66560} {
		payload := bytes.Repeat([]byte{0x5a}, size)
		var wire bytes.Buffer
		if err := WriteFrame(&wire, payload); err != nil {
			t.Fatalf("write size %d: %v", size, err)
		}
		got, err := ReadFrameInto(&wire, make([]byte, MaxPayloadSize))
		if err != nil {
			t.Fatalf("read size %d: %v", size, err)
		}
		if !bytes.Equal(got, payload) {
			t.Fatalf("size %d round trip mismatch", size)
		}
	}
}

func TestWriteRejectsOutOfRange(t *testing.T) {
	if err := WriteFrame(&bytes.Buffer{}, nil); !errors.Is(err, ErrPayloadOutOfRange) {
		t.Fatalf("empty payload error = %v", err)
	}
	if err := WriteFrame(&bytes.Buffer{}, make([]byte, MaxPayloadSize+1)); !errors.Is(err, ErrPayloadOutOfRange) {
		t.Fatalf("oversize payload error = %v", err)
	}
}

func TestReadRejectsShortBuffer(t *testing.T) {
	var wire bytes.Buffer
	if err := WriteFrame(&wire, make([]byte, 8)); err != nil {
		t.Fatalf("write: %v", err)
	}
	if _, err := ReadFrameInto(&wire, make([]byte, 7)); !errors.Is(err, ErrBufferTooSmall) {
		t.Fatalf("short buffer error = %v", err)
	}
}
