// corpus-transform 量变换后的编码长度和耗时，用于决定版本 2 是否保留
// delta-u32 / byte-shuffle 路线。输出按 TSV 的 id 对齐。
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"time"

	"github.com/klauspost/compress/zstd"

	"yumedisk/compact"
)

type sliceMeta struct {
	ID   string `json:"id"`
	File string `json:"file"`
}

func main() {
	dir := flag.String("dir", "", "manifest.jsonl 所在目录")
	out := flag.String("out", "", "输出 TSV")
	flag.Parse()
	if *dir == "" || *out == "" {
		fmt.Fprintln(os.Stderr, "usage: corpus-transform -dir slices -out transform.tsv")
		os.Exit(2)
	}

	encoder, err := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.EncoderLevelFromZstd(1)))
	if err != nil {
		panic(err)
	}
	defer encoder.Close()

	manifest, err := os.Open(filepath.Join(*dir, "manifest.jsonl"))
	if err != nil {
		panic(err)
	}
	defer manifest.Close()

	var builder []byte
	builder = append(builder, "id\tdelta32_len\tdelta32_ns\tdelta16_len\tdelta16_ns\tshuffle16_len\tshuffle16_ns\n"...)
	scanner := bufio.NewScanner(manifest)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for scanner.Scan() {
		var meta sliceMeta
		if err := json.Unmarshal(scanner.Bytes(), &meta); err != nil {
			panic(err)
		}
		raw, err := os.ReadFile(filepath.Join(*dir, filepath.FromSlash(meta.File)))
		if err != nil {
			panic(err)
		}
		delta, err := compact.DeltaU32(raw)
		if err != nil {
			continue
		}
		delta16, err := compact.DeltaU16(raw)
		if err != nil {
			continue
		}
		shuffled, err := compact.Shuffle16(raw)
		if err != nil {
			continue
		}
		deltaLen, deltaNS := measure(encoder, delta)
		delta16Len, delta16NS := measure(encoder, delta16)
		shuffleLen, shuffleNS := measure(encoder, shuffled)
		builder = append(builder, []byte(fmt.Sprintf("%s\t%d\t%d\t%d\t%d\t%d\t%d\n",
			meta.ID, deltaLen, deltaNS, delta16Len, delta16NS, shuffleLen, shuffleNS))...)
	}
	if err := scanner.Err(); err != nil {
		panic(err)
	}
	if err := os.WriteFile(*out, builder, 0o644); err != nil {
		panic(err)
	}
}

const (
	minBatch = 64
	maxBatch = 512
	window   = 2 * time.Millisecond
)

// measure 与 corpus-measure 的计时一致：批量至少 64 次、上限 512 次，
// 三轮取每轮最低的单次耗时。
func measure(encoder *zstd.Encoder, input []byte) (int, int) {
	buf := make([]byte, 0, len(input)+1024)
	buf = encoder.EncodeAll(input, buf[:0])
	bodyLen := len(buf)

	batch := 1
	for {
		start := time.Now()
		for n := 0; n < batch; n++ {
			buf = encoder.EncodeAll(input, buf[:0])
		}
		if batch >= minBatch && (time.Since(start) >= window || batch >= maxBatch) {
			break
		}
		batch *= 2
		if batch > maxBatch {
			batch = maxBatch
		}
	}

	best := 0
	for attempt := 0; attempt < 5 && best == 0; attempt++ {
		for round := 0; round < 3; round++ {
			start := time.Now()
			for n := 0; n < batch; n++ {
				buf = encoder.EncodeAll(input, buf[:0])
			}
			elapsed := time.Since(start).Nanoseconds()
			if elapsed <= 0 {
				continue
			}
			per := int(elapsed / int64(batch))
			if best == 0 || per < best {
				best = per
			}
		}
	}
	return bodyLen, best
}
