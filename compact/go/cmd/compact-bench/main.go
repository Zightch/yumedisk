package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"time"

	compact "yumedisk/compact"
)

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

type sample struct {
	class string
	size  int
	data  []byte
}

type stats struct {
	MedianNs float64 `json:"median_ns"`
	P95Ns    float64 `json:"p95_ns"`
	MeanNs   float64 `json:"mean_ns"`
	Samples  int     `json:"samples"`
}

type candidateReport struct {
	Candidate     string   `json:"candidate"`
	Code          byte     `json:"code"`
	Representable bool     `json:"representable"`
	WireBytes     *int     `json:"wire_bytes,omitempty"`
	Ratio         *float64 `json:"ratio,omitempty"`
	MeetsFloor    bool     `json:"meets_floor"`
	EncodeNs      *stats   `json:"encode_ns,omitempty"`
	DecodeNs      *stats   `json:"decode_ns,omitempty"`
}

type sampleReport struct {
	Class      string            `json:"class"`
	Size       int               `json:"size"`
	Candidates []candidateReport `json:"candidates"`
}

type config struct {
	Warmup int `json:"warmup"`
	Iters  int `json:"iters"`
	Runs   int `json:"runs"`
}

type report struct {
	Schema   int            `json:"schema"`
	Language string         `json:"language"`
	Host     map[string]any `json:"host"`
	Config   config         `json:"config"`
	Samples  []sampleReport `json:"samples"`
}

func loadCorpus(directory string) ([]sample, error) {
	entries, err := os.ReadDir(directory)
	if err != nil {
		return nil, err
	}
	var samples []sample
	for _, entry := range entries {
		if entry.IsDir() || !strings.HasSuffix(entry.Name(), ".bin") {
			continue
		}
		stem := strings.TrimSuffix(entry.Name(), ".bin")
		split := strings.LastIndex(stem, "-")
		if split <= 0 {
			continue
		}
		size, err := strconv.Atoi(stem[split+1:])
		if err != nil {
			continue
		}
		data, err := os.ReadFile(filepath.Join(directory, entry.Name()))
		if err != nil {
			return nil, err
		}
		if len(data) != size {
			return nil, fmt.Errorf("%s: %d bytes, expected %d", entry.Name(), len(data), size)
		}
		samples = append(samples, sample{class: stem[:split], size: size, data: data})
	}
	sort.Slice(samples, func(left, right int) bool {
		if samples[left].class != samples[right].class {
			return samples[left].class < samples[right].class
		}
		return samples[left].size < samples[right].size
	})
	return samples, nil
}

func summarize(values []float64) stats {
	if len(values) == 0 {
		return stats{}
	}
	sort.Float64s(values)
	count := len(values)
	var median float64
	if count%2 == 0 {
		median = (values[count/2-1] + values[count/2]) / 2
	} else {
		median = values[count/2]
	}
	p95Index := int(float64(count)*0.95+0.999999) - 1
	if p95Index < 0 {
		p95Index = 0
	}
	if p95Index >= count {
		p95Index = count - 1
	}
	sum := 0.0
	for _, value := range values {
		sum += value
	}
	return stats{
		MedianNs: median,
		P95Ns:    values[p95Index],
		MeanNs:   sum / float64(count),
		Samples:  count,
	}
}

func batchSize(length int) int {
	if length < 4096 {
		return 16
	}
	return 1
}

func measure(encoder *compact.Encoder, c candidate, data []byte, config config) candidateReport {
	body, err := c.encode(encoder, data)
	if err != nil || len(body) > compact.MaxRawBytes {
		return candidateReport{Candidate: c.name, Code: c.code, Representable: false}
	}

	for range config.Warmup {
		if _, err := c.encode(encoder, data); err != nil {
			return candidateReport{Candidate: c.name, Code: c.code, Representable: false}
		}
	}

	batch := batchSize(len(data))
	encodeSamples := make([]float64, 0, config.Runs*config.Iters)
	for range config.Runs {
		for range config.Iters {
			start := time.Now()
			for range batch {
				if _, err := c.encode(encoder, data); err != nil {
					return candidateReport{Candidate: c.name, Code: c.code, Representable: false}
				}
			}
			encodeSamples = append(encodeSamples, float64(time.Since(start).Nanoseconds())/float64(batch))
		}
	}

	for range config.Warmup {
		if _, err := encoder.Decode(c.code, body, len(data)); err != nil {
			return candidateReport{Candidate: c.name, Code: c.code, Representable: false}
		}
	}
	decodeSamples := make([]float64, 0, config.Runs*config.Iters)
	for range config.Runs {
		for range config.Iters {
			start := time.Now()
			for range batch {
				if _, err := encoder.Decode(c.code, body, len(data)); err != nil {
					return candidateReport{Candidate: c.name, Code: c.code, Representable: false}
				}
			}
			decodeSamples = append(decodeSamples, float64(time.Since(start).Nanoseconds())/float64(batch))
		}
	}

	encodeStats := summarize(encodeSamples)
	decodeStats := summarize(decodeSamples)
	wireBytes := len(body)
	ratio := float64(wireBytes) / float64(len(data))
	meetsFloor := c.code == compact.CodecRaw || c.code == compact.CodecSolidByte ||
		compact.MeetsSavingsFloor(len(data), wireBytes)

	return candidateReport{
		Candidate:     c.name,
		Code:          c.code,
		Representable: true,
		WireBytes:     &wireBytes,
		Ratio:         &ratio,
		MeetsFloor:    meetsFloor,
		EncodeNs:      &encodeStats,
		DecodeNs:      &decodeStats,
	}
}

func main() {
	corpus := flag.String("corpus", "", "corpus directory written by compact-bench corpus")
	out := flag.String("out", "", "write JSON here instead of stdout")
	warmup := flag.Int("warmup", 3, "warmup operations per candidate")
	iters := flag.Int("iters", 10, "timed operations per run")
	runs := flag.Int("runs", 3, "timed rounds")
	flag.Parse()

	if *corpus == "" {
		fmt.Fprintln(os.Stderr, "usage: compact-bench --corpus <directory> [--out file]")
		os.Exit(1)
	}
	if *iters <= 0 || *runs <= 0 {
		fmt.Fprintln(os.Stderr, "--iters and --runs must be positive")
		os.Exit(1)
	}

	samples, err := loadCorpus(*corpus)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	if len(samples) == 0 {
		fmt.Fprintln(os.Stderr, "corpus is empty")
		os.Exit(1)
	}

	encoder, err := compact.NewEncoder()
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	defer encoder.Close()

	config := config{Warmup: *warmup, Iters: *iters, Runs: *runs}
	result := report{
		Schema:   1,
		Language: "go",
		Host:     map[string]any{"os": runtime.GOOS, "arch": runtime.GOARCH},
		Config:   config,
		Samples:  make([]sampleReport, 0, len(samples)),
	}
	for _, item := range samples {
		row := sampleReport{Class: item.class, Size: item.size}
		for _, c := range candidates {
			row.Candidates = append(row.Candidates, measure(encoder, c, item.data, config))
		}
		result.Samples = append(result.Samples, row)
	}

	data, err := json.MarshalIndent(result, "", "  ")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	if *out == "" {
		fmt.Println(string(data))
		return
	}
	if err := os.WriteFile(*out, data, 0o644); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Fprintf(os.Stderr, "go report written to %s\n", *out)
}
