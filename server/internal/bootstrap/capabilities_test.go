package bootstrap

import (
	"errors"
	"reflect"
	"testing"
)

func TestCapabilitiesRoundTrip(t *testing.T) {
	payload, err := EncodeCapabilities(map[string]string{"zstd": "true", "tls": "true"})
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	if string(payload) != "tls: true\r\nzstd: true\r\n" {
		t.Fatalf("unexpected payload: %q", payload)
	}
	parsed, err := ParseCapabilities(payload)
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if !reflect.DeepEqual(parsed, map[string]string{"tls": "true", "zstd": "true"}) {
		t.Fatalf("unexpected capabilities: %#v", parsed)
	}
}

func TestParseCapabilitiesRejectsInvalidPayloads(t *testing.T) {
	tests := [][]byte{
		{0xff},
		[]byte("tls: true"),
		[]byte("TLS: true\r\n"),
		[]byte("tls:true\r\n"),
		[]byte("tls: true\r\ntls: true\r\n"),
		[]byte("tls: tr\x00ue\r\n"),
		[]byte("tls: tr\u0085ue\r\n"),
		[]byte("tls: true\n"),
	}
	for _, payload := range tests {
		if _, err := ParseCapabilities(payload); !errors.Is(err, ErrInvalidCapabilities) {
			t.Errorf("payload %q: expected invalid capabilities, got %v", payload, err)
		}
	}
}
