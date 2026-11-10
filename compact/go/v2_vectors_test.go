package compact

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

func v2VectorPath(t *testing.T, name string) string {
	t.Helper()
	path := filepath.Join("..", "vectors", "v2", name)
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("vector file %s: %v", path, err)
	}
	return path
}

func loadV2JSON(t *testing.T, name string, target any) {
	t.Helper()
	data, err := os.ReadFile(v2VectorPath(t, name))
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(data, target); err != nil {
		t.Fatal(err)
	}
}

type v2PolicyFile struct {
	Version int             `json:"version"`
	Entries []v2PolicyEntry `json:"entries"`
}

type v2PolicyEntry struct {
	Input string  `json:"input"`
	Gbps  float64 `json:"gbps"`
	Code  byte    `json:"code"`
}

func TestV2Inputs(t *testing.T) {
	var file inputsFile
	loadV2JSON(t, "inputs.json", &file)
	if file.Version != 2 {
		t.Fatalf("unexpected version %d", file.Version)
	}
	if len(file.Inputs) == 0 {
		t.Fatal("no inputs")
	}
	for _, input := range file.Inputs {
		data := decodeBase64(t, input.DataB64)
		if len(data) != input.Size {
			t.Fatalf("%s: size %d, expected %d", input.Name, len(data), input.Size)
		}
		if sha256Hex(data) != input.Sha256 {
			t.Fatalf("%s: sha mismatch", input.Name)
		}
	}
}

func TestV2DecodeAllEncodings(t *testing.T) {
	for _, name := range []string{"rust-encodings.json", "go-encodings.json"} {
		var file encodingsFile
		loadV2JSON(t, name, &file)
		if file.Version != 2 {
			t.Fatalf("%s: unexpected version %d", name, file.Version)
		}
		encoder, err := NewEncoder()
		if err != nil {
			t.Fatal(err)
		}
		for _, encoding := range file.Encodings {
			body := decodeBase64(t, encoding.BodyB64)
			decoded, err := encoder.Decode(encoding.Code, body, encoding.PlainLen)
			if err != nil {
				encoder.Close()
				t.Fatalf("%s / %s / %s: %v", name, encoding.Input, encoding.Codec, err)
			}
			if sha256Hex(decoded) != encoding.PlainSha256 {
				encoder.Close()
				t.Fatalf("%s / %s / %s: sha mismatch", name, encoding.Input, encoding.Codec)
			}
		}
		encoder.Close()
	}
}

func TestV2ContextAcceptsOnlyV2Codes(t *testing.T) {
	var file encodingsFile
	loadV2JSON(t, "go-encodings.json", &file)
	context, err := NewContext(VersionV2)
	if err != nil {
		t.Fatal(err)
	}
	defer context.Close()
	for _, encoding := range file.Encodings {
		body := decodeBase64(t, encoding.BodyB64)
		allowed := encoding.Code == CodecRaw || encoding.Code == CodecZstd1 ||
			encoding.Code == CodecZstd3 || encoding.Code == CodecZstdHigh ||
			encoding.Code == CodecDeltaU32Zstd1 || encoding.Code == CodecShuffle16Zstd1 ||
			encoding.Code == CodecSolidByte
		decoded, err := context.Decode(encoding.Code, body, encoding.PlainLen)
		if !allowed {
			if err == nil {
				t.Fatalf("%s: code %d should be rejected by v2", encoding.Codec, encoding.Code)
			}
			continue
		}
		if err != nil {
			t.Fatalf("%s: %v", encoding.Codec, err)
		}
		if sha256Hex(decoded) != encoding.PlainSha256 {
			t.Fatalf("%s: sha mismatch", encoding.Codec)
		}
	}
}

func TestV2PolicyVector(t *testing.T) {
	var inputs inputsFile
	loadV2JSON(t, "inputs.json", &inputs)
	byName := make(map[string][]byte, len(inputs.Inputs))
	for _, input := range inputs.Inputs {
		byName[input.Name] = decodeBase64(t, input.DataB64)
	}

	var policy v2PolicyFile
	loadV2JSON(t, "policy.json", &policy)
	if policy.Version != 2 {
		t.Fatalf("unexpected policy version %d", policy.Version)
	}
	for _, entry := range policy.Entries {
		data, ok := byName[entry.Input]
		if !ok {
			t.Fatalf("unknown input %s", entry.Input)
		}
		context, err := NewContext(VersionV2)
		if err != nil {
			t.Fatal(err)
		}
		code, _, err := context.EncodeAt(data, entry.Gbps)
		context.Close()
		if err != nil {
			t.Fatalf("%s @ %.1f Gbps: %v", entry.Input, entry.Gbps, err)
		}
		if code != entry.Code {
			t.Fatalf("%s @ %.1f Gbps: code %d, want %d", entry.Input, entry.Gbps, code, entry.Code)
		}
	}
}
