package compact

import (
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

type inputsFile struct {
	Version int          `json:"version"`
	Inputs  []inputEntry `json:"inputs"`
}

type inputEntry struct {
	Name    string `json:"name"`
	Class   string `json:"class"`
	Size    int    `json:"size"`
	DataB64 string `json:"data_b64"`
	Sha256  string `json:"sha256"`
}

type encodingsFile struct {
	Version   int             `json:"version"`
	Encodings []encodingEntry `json:"encodings"`
}

type encodingEntry struct {
	Input       string `json:"input"`
	Codec       string `json:"codec"`
	Code        byte   `json:"code"`
	BodyB64     string `json:"body_b64"`
	PlainLen    int    `json:"plain_len"`
	PlainSha256 string `json:"plain_sha256"`
}

type malformedFile struct {
	Version int              `json:"version"`
	Cases   []malformedEntry `json:"cases"`
}

type malformedEntry struct {
	Name        string `json:"name"`
	Code        byte   `json:"code"`
	ExpectedLen int    `json:"expected_len"`
	BodyB64     string `json:"body_b64"`
	Error       string `json:"error"`
}

func vectorPath(t *testing.T, name string) string {
	t.Helper()
	path := filepath.Join("..", "vectors", "v1", name)
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("vector file %s: %v", path, err)
	}
	return path
}

func loadJSON(t *testing.T, name string, target any) {
	t.Helper()
	data, err := os.ReadFile(vectorPath(t, name))
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(data, target); err != nil {
		t.Fatal(err)
	}
}

func decodeBase64(t *testing.T, value string) []byte {
	t.Helper()
	data, err := base64.StdEncoding.DecodeString(value)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func sha256Hex(data []byte) string {
	digest := sha256.Sum256(data)
	return hex.EncodeToString(digest[:])
}

func TestInputsVectors(t *testing.T) {
	var file inputsFile
	loadJSON(t, "inputs.json", &file)
	if file.Version != 1 {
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

func TestDecodeRustEncodings(t *testing.T) {
	var file encodingsFile
	loadJSON(t, "rust-encodings.json", &file)
	if file.Version != 1 {
		t.Fatalf("unexpected version %d", file.Version)
	}

	encoder, err := NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()

	for _, encoding := range file.Encodings {
		body := decodeBase64(t, encoding.BodyB64)
		decoded, err := encoder.Decode(encoding.Code, body, encoding.PlainLen)
		if err != nil {
			t.Fatalf("%s / %s: %v", encoding.Input, encoding.Codec, err)
		}
		if len(decoded) != encoding.PlainLen {
			t.Fatalf("%s / %s: length %d, expected %d", encoding.Input, encoding.Codec, len(decoded), encoding.PlainLen)
		}
		if sha256Hex(decoded) != encoding.PlainSha256 {
			t.Fatalf("%s / %s: sha mismatch", encoding.Input, encoding.Codec)
		}
	}
}

func TestMalformedVectors(t *testing.T) {
	var file malformedFile
	loadJSON(t, "malformed.json", &file)
	if file.Version != 1 {
		t.Fatalf("unexpected version %d", file.Version)
	}

	encoder, err := NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()

	for _, testCase := range file.Cases {
		body := decodeBase64(t, testCase.BodyB64)
		_, err := encoder.Decode(testCase.Code, body, testCase.ExpectedLen)
		if err == nil {
			t.Fatalf("%s: expected %s, got success", testCase.Name, testCase.Error)
		}
		if kind := string(KindOf(err)); kind != testCase.Error {
			t.Fatalf("%s: got %s (%v), expected %s", testCase.Name, kind, err, testCase.Error)
		}
	}
}

func xorshiftBytes(length int, state uint64) []byte {
	output := make([]byte, 0, length)
	for len(output) < length {
		state ^= state << 13
		state ^= state >> 7
		state ^= state << 17
		output = append(output,
			byte(state), byte(state>>8), byte(state>>16), byte(state>>24),
			byte(state>>32), byte(state>>40), byte(state>>48), byte(state>>56))
	}
	return output[:length]
}

func textBytes(length int) []byte {
	line := []byte("2026-10-24T12:00:00Z storer read_at offset=0x00000000 len=32768 status=ok\n")
	output := make([]byte, 0, length)
	for len(output) < length {
		output = append(output, line...)
	}
	return output[:length]
}

func counterBytes(length int) []byte {
	output := make([]byte, 0, length)
	var value uint32
	for len(output) < length {
		output = append(output, byte(value), byte(value>>8), byte(value>>16), byte(value>>24))
		value++
	}
	return output[:length]
}

func TestRoundTrip(t *testing.T) {
	encoder, err := NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()

	cases := map[byte][][]byte{
		CodecRaw:      {textBytes(4096)},
		CodecZstd1:    {textBytes(4096), counterBytes(16384)},
		CodecZstd3:    {textBytes(32768)},
		CodecZstdHigh: {textBytes(32768)},
		CodecSolidByte: {
			make([]byte, 16384),
			bytesOf(0xA5, 8192),
		},
	}
	for code, inputs := range cases {
		for _, input := range inputs {
			body, err := encoder.Encode(code, input)
			if err != nil {
				t.Fatalf("code %d encode: %v", code, err)
			}
			decoded, err := encoder.Decode(code, body, len(input))
			if err != nil {
				t.Fatalf("code %d decode: %v", code, err)
			}
			if string(decoded) != string(input) {
				t.Fatalf("code %d roundtrip mismatch", code)
			}
		}
	}

	for _, chunkSize := range []int{ChunkedFlate4K, ChunkedFlate8K} {
		for _, length := range []int{1, 1023, 4096, 4097, 8193, MaxRawBytes} {
			input := textBytes(length)
			body, err := encoder.EncodeChunked(input, chunkSize)
			if err != nil {
				t.Fatalf("chunked %d/%d encode: %v", chunkSize, length, err)
			}
			decoded, err := encoder.Decode(CodecChunkedFlate, body, len(input))
			if err != nil {
				t.Fatalf("chunked %d/%d decode: %v", chunkSize, length, err)
			}
			if string(decoded) != string(input) {
				t.Fatalf("chunked %d/%d roundtrip mismatch", chunkSize, length)
			}
		}
	}
}

func bytesOf(value byte, length int) []byte {
	output := make([]byte, length)
	for index := range output {
		output[index] = value
	}
	return output
}

func TestEncodeWithFallback(t *testing.T) {
	encoder, err := NewEncoder()
	if err != nil {
		t.Fatal(err)
	}
	defer encoder.Close()

	random := xorshiftBytes(4096, 0x123456789abcdef0)
	body, err := encoder.EncodeWithFallback(CodecZstd3, random)
	if err != nil {
		t.Fatal(err)
	}
	if string(body) != string(random) {
		t.Fatal("incompressible payload should fall back to raw bytes")
	}

	text := textBytes(8192)
	if _, err := encoder.EncodeWithFallback(CodecZstd3, text); err != nil {
		t.Fatal(err)
	}
}

func TestClassifierMatchesRust(t *testing.T) {
	if Classify(nil) != ClassEmpty {
		t.Fatal("empty")
	}
	if Classify(bytesOf(7, 8192)) != ClassSolidByte {
		t.Fatal("solid")
	}
	if Classify(xorshiftBytes(8192, 0xfeedfacecafebeef)) != ClassIncompressible {
		t.Fatal("random")
	}
	if Classify(textBytes(8192)) != ClassText {
		t.Fatal("text")
	}
	if Classify(counterBytes(8192)) != ClassStructured {
		t.Fatal("counter")
	}
	sparse := make([]byte, 8192)
	sparse[100] = 1
	if Classify(sparse) != ClassSparse {
		t.Fatal("sparse")
	}
}

func TestSelectBands(t *testing.T) {
	cases := []struct {
		class   PayloadClass
		length  int
		profile Profile
		want    byte
	}{
		{ClassEmpty, 0, ProfileBalanced, CodecRaw},
		{ClassSolidByte, 4096, ProfileBalanced, CodecSolidByte},
		{ClassIncompressible, 4096, ProfileNetwork, CodecRaw},
		{ClassText, 512, ProfileBalanced, CodecRaw},
		{ClassText, 2048, ProfileBalanced, CodecZstd1},
		{ClassText, 8192, ProfileBalanced, CodecZstd3},
		{ClassText, 32768, ProfileBalanced, CodecZstd3},
		{ClassText, 8192, ProfileNetwork, CodecZstd3},
		{ClassSparse, 4096, ProfileBalanced, CodecZstdHigh},
		{ClassStructured, 32768, ProfileBalanced, CodecZstd3},
		{ClassStructured, 32768, ProfileNetwork, CodecZstdHigh},
		{ClassText, 8192, ProfileCPU, CodecZstd1},
	}
	for _, testCase := range cases {
		if got := Select(testCase.class, testCase.length, testCase.profile); got != testCase.want {
			t.Fatalf("%s/%d/%s: got %d, want %d", testCase.class, testCase.length, testCase.profile, got, testCase.want)
		}
	}
}

func TestSavingsFloor(t *testing.T) {
	if MinimumSavings(100) != 64 {
		t.Fatal("small payload floor")
	}
	if MinimumSavings(4096) != 205 {
		t.Fatal("5 percent floor")
	}
	if !MeetsSavingsFloor(4096, 3888) || MeetsSavingsFloor(4096, 3900) {
		t.Fatal("savings floor boundary")
	}
}
