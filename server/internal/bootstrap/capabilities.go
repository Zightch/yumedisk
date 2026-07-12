package bootstrap

import (
	"errors"
	"fmt"
	"sort"
	"strings"
	"unicode"
	"unicode/utf8"
)

var ErrInvalidCapabilities = errors.New("invalid hello capabilities")

// EncodeCapabilities produces the canonical UTF-8 wire representation used by
// the Hello response body. Keys are sorted so logs and tests remain stable.
func EncodeCapabilities(capabilities map[string]string) ([]byte, error) {
	keys := make([]string, 0, len(capabilities))
	for key, value := range capabilities {
		if !validCapabilityKey(key) || !validCapabilityValue(value) {
			return nil, fmt.Errorf("%w: invalid %q", ErrInvalidCapabilities, key)
		}
		keys = append(keys, key)
	}
	sort.Strings(keys)

	var builder strings.Builder
	for _, key := range keys {
		builder.WriteString(key)
		builder.WriteString(": ")
		builder.WriteString(capabilities[key])
		builder.WriteString("\r\n")
	}
	return []byte(builder.String()), nil
}

// ParseCapabilities strictly validates the complete Hello response body.
func ParseCapabilities(payload []byte) (map[string]string, error) {
	if !utf8.Valid(payload) {
		return nil, fmt.Errorf("%w: payload is not utf-8", ErrInvalidCapabilities)
	}
	capabilities := make(map[string]string)
	if len(payload) == 0 {
		return capabilities, nil
	}
	text := string(payload)
	if !strings.HasSuffix(text, "\r\n") {
		return nil, fmt.Errorf("%w: missing line terminator", ErrInvalidCapabilities)
	}
	for _, line := range strings.Split(text[:len(text)-2], "\r\n") {
		key, value, ok := strings.Cut(line, ": ")
		if !ok || !validCapabilityKey(key) || !validCapabilityValue(value) {
			return nil, fmt.Errorf("%w: malformed line", ErrInvalidCapabilities)
		}
		if _, exists := capabilities[key]; exists {
			return nil, fmt.Errorf("%w: duplicate key %q", ErrInvalidCapabilities, key)
		}
		capabilities[key] = value
	}
	return capabilities, nil
}

func validCapabilityKey(key string) bool {
	if key == "" || key[0] < 'a' || key[0] > 'z' {
		return false
	}
	for _, char := range []byte(key[1:]) {
		if (char < 'a' || char > 'z') && (char < '0' || char > '9') && char != '-' {
			return false
		}
	}
	return true
}

func validCapabilityValue(value string) bool {
	if !utf8.ValidString(value) {
		return false
	}
	for _, char := range value {
		if unicode.IsControl(char) {
			return false
		}
	}
	return true
}
