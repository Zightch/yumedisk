package main

import (
	"encoding/base64"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	compact "yumedisk/compact"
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

type candidate struct {
	name      string
	code      byte
	chunkSize int
}

var candidates = []candidate{
	{name: "raw", code: compact.CodecRaw},
	{name: "zstd-1", code: compact.CodecZstd1},
	{name: "zstd-3", code: compact.CodecZstd3},
	{name: "zstd-high", code: compact.CodecZstdHigh},
	{name: "chunked-flate-4k", code: compact.CodecChunkedFlate, chunkSize: compact.ChunkedFlate4K},
	{name: "chunked-flate-8k", code: compact.CodecChunkedFlate, chunkSize: compact.ChunkedFlate8K},
	{name: "solid-byte", code: compact.CodecSolidByte},
}

func (c candidate) encode(encoder *compact.Encoder, input []byte) ([]byte, error) {
	if c.chunkSize > 0 {
		return encoder.EncodeChunked(input, c.chunkSize)
	}
	return encoder.Encode(c.code, input)
}

func main() {
	vectors := flag.String("vectors", "../vectors/v1", "directory containing inputs.json")
	out := flag.String("out", "", "output file (default <vectors>/go-encodings.json)")
	flag.Parse()

	inputPath := filepath.Join(*vectors, "inputs.json")
	data, err := os.ReadFile(inputPath)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	var inputs inputsFile
	if err := json.Unmarshal(data, &inputs); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}

	encoder, err := compact.NewEncoder()
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	defer encoder.Close()

	result := encodingsFile{Version: 1}
	for _, input := range inputs.Inputs {
		plain, err := base64.StdEncoding.DecodeString(input.DataB64)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		if len(plain) == 0 {
			continue
		}
		for _, c := range candidates {
			body, err := c.encode(encoder, plain)
			if err != nil {
				continue
			}
			result.Encodings = append(result.Encodings, encodingEntry{
				Input:       input.Name,
				Codec:       c.name,
				Code:        c.code,
				BodyB64:     base64.StdEncoding.EncodeToString(body),
				PlainLen:    len(plain),
				PlainSha256: input.Sha256,
			})
		}
	}

	outputPath := *out
	if outputPath == "" {
		outputPath = filepath.Join(*vectors, "go-encodings.json")
	}
	encoded, err := json.MarshalIndent(result, "", "  ")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	if err := os.WriteFile(outputPath, encoded, 0o644); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Println(outputPath)
}
