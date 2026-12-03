package main

import (
	"bufio"
	"bytes"
	"compress/flate"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"

	"github.com/klauspost/compress/zstd"

	"yumedisk/compact"
)

type sliceMeta struct {
	ID     string `json:"id"`
	FS     string `json:"fs"`
	Region string `json:"region"`
	Class  string `json:"class"`
	Size   int    `json:"size"`
	File   string `json:"file"`
}

type row struct {
	impl         string
	fs           string
	region       string
	class        string
	size         int
	id           string
	payloadClass string
	balancedCode string
	balancedWire int
	networkCode  string
	networkWire  int
	zstd1        int
	zstd3        int
	zstdHigh     int
	flate4k      int
	flate8k      int
	zstd1Ns      int
	zstd3Ns      int
	zstdHighNs   int
	feature      string
}

func main() {
	dir := flag.String("dir", "", "manifest.jsonl 所在目录")
	out := flag.String("out", "", "写出 TSV 的路径")
	summarize := flag.String("summarize", "", "用逗号分开的 TSV，汇总后写到 -out")
	flag.Parse()
	if *summarize != "" {
		if err := writeSummary(*summarize, *out); err != nil {
			exitErr(err)
		}
		return
	}
	if *dir == "" || *out == "" {
		fmt.Fprintln(os.Stderr, "usage: corpus-measure -dir slices -out go.tsv")
		os.Exit(2)
	}
	if err := measure(*dir, *out); err != nil {
		exitErr(err)
	}
}

func measure(dir, outPath string) error {
	metas, err := readManifest(filepath.Join(dir, "manifest.jsonl"))
	if err != nil {
		return err
	}
	encoder, err := compact.NewEncoder()
	if err != nil {
		return err
	}
	defer encoder.Close()
	flateMeasure, err := newFlateCounter()
	if err != nil {
		return err
	}
	defer flateMeasure.close()
	zstdFast, err := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.EncoderLevelFromZstd(1)))
	if err != nil {
		return err
	}
	defer zstdFast.Close()
	zstdDefault, err := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.EncoderLevelFromZstd(3)))
	if err != nil {
		return err
	}
	defer zstdDefault.Close()
	zstdHigh, err := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.EncoderLevelFromZstd(10)))
	if err != nil {
		return err
	}
	defer zstdHigh.Close()

	var builder strings.Builder
	builder.WriteString(headerLine())
	zeroTiming := 0
	for _, meta := range metas {
		raw, err := os.ReadFile(filepath.Join(dir, filepath.FromSlash(meta.File)))
		if err != nil {
			return err
		}
		if len(raw) != meta.Size {
			return fmt.Errorf("%s has %d bytes, manifest says %d", meta.ID, len(raw), meta.Size)
		}
		class := string(compact.Classify(raw))
		feature := string(compact.FeatureClassOf(raw))
		balanced := compact.Select(compact.PayloadClass(class), len(raw), compact.ProfileBalanced)
		network := compact.Select(compact.PayloadClass(class), len(raw), compact.ProfileNetwork)
		balancedBody, err := encoder.EncodeWithFallback(balanced, raw)
		if err != nil {
			return err
		}
		networkBody, err := encoder.EncodeWithFallback(network, raw)
		if err != nil {
			return err
		}
		flate4k, err := flateMeasure.wireLen(raw, flateChunk4K)
		if err != nil {
			return err
		}
		flate8k, err := flateMeasure.wireLen(raw, flateChunk8K)
		if err != nil {
			return err
		}
		zstd1Ns := minEncodeNs(zstdFast, raw)
		zstd3Ns := minEncodeNs(zstdDefault, raw)
		zstdHighNs := minEncodeNs(zstdHigh, raw)
		if zstd1Ns <= 0 || zstd3Ns <= 0 || zstdHighNs <= 0 {
			zeroTiming++
		}
		line := row{
			impl:         "go",
			fs:           meta.FS,
			region:       meta.Region,
			class:        meta.Class,
			size:         meta.Size,
			id:           meta.ID,
			payloadClass: class,
			feature:      feature,
			balancedCode: compact.CodecLabel(balancedCode(balancedBody, raw, balanced)),
			balancedWire: len(balancedBody),
			networkCode:  compact.CodecLabel(networkCode(networkBody, raw, network)),
			networkWire:  len(networkBody),
			zstd1:        len(zstdFast.EncodeAll(raw, nil)),
			zstd3:        len(zstdDefault.EncodeAll(raw, nil)),
			zstdHigh:     len(zstdHigh.EncodeAll(raw, nil)),
			flate4k:      flate4k,
			flate8k:      flate8k,
			zstd1Ns:      zstd1Ns,
			zstd3Ns:      zstd3Ns,
			zstdHighNs:   zstdHighNs,
		}
		builder.WriteString(line.format())
	}
	if zeroTiming > 0 {
		fmt.Fprintf(os.Stderr, "corpus-measure: %d/%d windows have a zero timing\n", zeroTiming, len(metas))
	}
	return os.WriteFile(outPath, []byte(builder.String()), 0o644)
}

func balancedCode(body, raw []byte, selected byte) byte {
	if len(body) == len(raw) && selected != compact.CodecRaw && selected != compact.CodecSolidByte {
		return compact.CodecRaw
	}
	return selected
}

func networkCode(body, raw []byte, selected byte) byte {
	return balancedCode(body, raw, selected)
}

// flate4k / flate8k 是历史 TSV 里的测量列，用来对齐旧语料。压缩码 4 已从
// compact 删除，这里只量同口径的 body 长度，不再提供 wire 编解码实现。
const (
	flateChunk4K = 4 * 1024
	flateChunk8K = 8 * 1024

	flateBodyHeaderBytes  = 5
	flateChunkHeaderBytes = 3
)

type flateCounter struct {
	buffer bytes.Buffer
	writer *flate.Writer
}

func newFlateCounter() (*flateCounter, error) {
	counter := &flateCounter{}
	writer, err := flate.NewWriter(&counter.buffer, flate.BestCompression)
	if err != nil {
		return nil, err
	}
	counter.writer = writer
	return counter, nil
}

func (f *flateCounter) close() {
	if f.writer != nil {
		_ = f.writer.Close()
	}
}

// wireLen 返回分块 raw deflate body 的总长度：固定头 + 每块头 + 压缩或
// 原样保存的 payload。与旧编码器一致：压缩后没有变小的块按原字节保存。
func (f *flateCounter) wireLen(raw []byte, chunkSize int) (int, error) {
	count := (len(raw) + chunkSize - 1) / chunkSize
	total := flateBodyHeaderBytes + count*flateChunkHeaderBytes
	for start := 0; start < len(raw); start += chunkSize {
		end := start + chunkSize
		if end > len(raw) {
			end = len(raw)
		}
		chunk := raw[start:end]
		f.buffer.Reset()
		f.writer.Reset(&f.buffer)
		if _, err := f.writer.Write(chunk); err != nil {
			return 0, err
		}
		if err := f.writer.Close(); err != nil {
			return 0, err
		}
		if f.buffer.Len() < len(chunk) {
			total += f.buffer.Len()
		} else {
			total += len(chunk)
		}
	}
	return total, nil
}

// minEncodeNs 按批摊薄计时。单次计时在这台机器的时钟上会落成 0，
// 同一档的相邻样本还会被抢占拉高；先加大批量到一轮至少 2 ms，
// 再取三轮里每轮最低的单次耗时。抢占只会拉高某一轮，最低值更接近编码本身。
func minEncodeNs(encoder *zstd.Encoder, raw []byte) int {
	buf := make([]byte, 0, len(raw)+1024)
	buf = encoder.EncodeAll(raw, buf[:0])

	batch := 1
	for {
		start := time.Now()
		for n := 0; n < batch; n++ {
			buf = encoder.EncodeAll(raw, buf[:0])
		}
		if batch >= minTimingBatch && (time.Since(start) >= minTimingWindow || batch >= maxTimingBatch) {
			break
		}
		batch *= 2
		if batch > maxTimingBatch {
			batch = maxTimingBatch
		}
	}

	best := 0
	const rounds = 3
	for attempt := 0; attempt < 5 && best == 0; attempt++ {
		for round := 0; round < rounds; round++ {
			start := time.Now()
			for n := 0; n < batch; n++ {
				buf = encoder.EncodeAll(raw, buf[:0])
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
	return best
}

const (
	minTimingBatch  = 64
	maxTimingBatch  = 512
	minTimingWindow = 2 * time.Millisecond
)

func headerLine() string {
	return "impl\tfs\tregion\tclass\tsize\tid\tpayload_class\tbalanced_code\tbalanced_wire\tnetwork_code\tnetwork_wire\tzstd1\tzstd3\tzstd_high\tflate4k\tflate8k\tzstd1_ns\tzstd3_ns\tzstd_high_ns\n"
}

func (r row) format() string {
	return fmt.Sprintf("%s\t%s\t%s\t%s\t%d\t%s\t%s\t%s\t%d\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n",
		r.impl, r.fs, r.region, r.class, r.size, r.id, r.payloadClass,
		r.balancedCode, r.balancedWire, r.networkCode, r.networkWire,
		r.zstd1, r.zstd3, r.zstdHigh, r.flate4k, r.flate8k,
		r.zstd1Ns, r.zstd3Ns, r.zstdHighNs)
}

func readManifest(path string) ([]sliceMeta, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	var metas []sliceMeta
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if line == "" {
			continue
		}
		var meta sliceMeta
		if err := json.Unmarshal([]byte(line), &meta); err != nil {
			return nil, err
		}
		metas = append(metas, meta)
	}
	return metas, scanner.Err()
}

type agg struct {
	count        int
	raw          int
	classes      map[string]int
	balancedRaw  int
	balancedWire int
	networkWire  int
	zstd1        int
	zstd3        int
	zstdHigh     int
	flate4k      int
	flate8k      int
	flate4kRaw   int
	flate8kRaw   int
	zstd1Ns      int
	zstd3Ns      int
	zstdHighNs   int
	timed        int
}

func writeSummary(paths, outPath string) error {
	groups := map[string]map[string]*agg{}
	for _, path := range strings.Split(paths, ",") {
		rows, err := readRows(strings.TrimSpace(path))
		if err != nil {
			return err
		}
		for _, item := range rows {
			key := item.fs + "\t" + item.region + "\t" + item.class + "\t" + strconv.Itoa(item.size)
			byImpl := groups[key]
			if byImpl == nil {
				byImpl = map[string]*agg{}
				groups[key] = byImpl
			}
			itemAgg := byImpl[item.impl]
			if itemAgg == nil {
				itemAgg = &agg{classes: map[string]int{}}
				byImpl[item.impl] = itemAgg
			}
			itemAgg.count++
			itemAgg.raw += item.size
			itemAgg.classes[item.payloadClass]++
			if item.balancedCode == "raw" {
				itemAgg.balancedRaw++
			}
			itemAgg.balancedWire += item.balancedWire
			itemAgg.networkWire += item.networkWire
			itemAgg.zstd1 += item.zstd1
			itemAgg.zstd3 += item.zstd3
			itemAgg.zstdHigh += item.zstdHigh
			if item.flate4k > 0 {
				itemAgg.flate4k += item.flate4k
				itemAgg.flate4kRaw += item.size
			}
			if item.flate8k > 0 {
				itemAgg.flate8k += item.flate8k
				itemAgg.flate8kRaw += item.size
			}
			if item.zstd1Ns > 0 || item.zstd3Ns > 0 || item.zstdHighNs > 0 {
				itemAgg.zstd1Ns += item.zstd1Ns
				itemAgg.zstd3Ns += item.zstd3Ns
				itemAgg.zstdHighNs += item.zstdHighNs
				itemAgg.timed++
			}
		}
	}

	keys := make([]string, 0, len(groups))
	for key := range groups {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	var builder strings.Builder
	fmt.Fprintf(&builder, "fs\tregion\tclass\tsize\timpl\tn\traw_fallback\tclass_mix\tbalanced\tzstd1\tzstd3\tzstd_high\tflate4k\tflate8k\tnetwork\tzstd1_us\tzstd3_us\tzstd_high_us\n")
	for _, key := range keys {
		parts := strings.Split(key, "\t")
		impls := make([]string, 0, len(groups[key]))
		for impl := range groups[key] {
			impls = append(impls, impl)
		}
		sort.Strings(impls)
		for _, impl := range impls {
			item := groups[key][impl]
			fmt.Fprintf(&builder, "%s\t%s\t%s\t%s\t%s\t%d\t%d/%d\t%s\t%.3f\t%.3f\t%.3f\t%.3f\t%s\t%s\t%.3f\t%.1f\t%.1f\t%.1f\n",
				parts[0], parts[1], parts[2], parts[3], impl, item.count,
				item.balancedRaw, item.count, mix(item.classes),
				ratio(item.balancedWire, item.raw),
				ratio(item.zstd1, item.raw),
				ratio(item.zstd3, item.raw),
				ratio(item.zstdHigh, item.raw),
				partialRatio(item.flate4k, item.flate4kRaw),
				partialRatio(item.flate8k, item.flate8kRaw),
				ratio(item.networkWire, item.raw),
				micros(item.zstd1Ns, item.timed),
				micros(item.zstd3Ns, item.timed),
				micros(item.zstdHighNs, item.timed))
		}
	}
	if outPath == "" {
		fmt.Print(builder.String())
		return nil
	}
	return os.WriteFile(outPath, []byte(builder.String()), 0o644)
}

func mix(counts map[string]int) string {
	keys := make([]string, 0, len(counts))
	for key := range counts {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	parts := make([]string, 0, len(keys))
	for _, key := range keys {
		parts = append(parts, fmt.Sprintf("%s:%d", key, counts[key]))
	}
	return strings.Join(parts, ",")
}

func micros(totalNs, count int) float64 {
	if count == 0 {
		return 0
	}
	return float64(totalNs) / float64(count) / 1000
}

func ratio(wire, raw int) float64 {
	if raw == 0 {
		return 0
	}
	return float64(wire) / float64(raw)
}

func partialRatio(wire, raw int) string {
	if raw == 0 {
		return "-"
	}
	return fmt.Sprintf("%.3f", float64(wire)/float64(raw))
}

func readRows(path string) ([]row, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	var rows []row
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	first := true
	for scanner.Scan() {
		if first {
			first = false
			continue
		}
		fields := strings.Split(scanner.Text(), "\t")
		if len(fields) != 16 && len(fields) != 19 && len(fields) != 20 {
			return nil, fmt.Errorf("%s has %d columns", path, len(fields))
		}
		size, _ := strconv.Atoi(fields[4])
		balancedWire, _ := strconv.Atoi(fields[8])
		networkWire, _ := strconv.Atoi(fields[10])
		zstd1, _ := strconv.Atoi(fields[11])
		zstd3, _ := strconv.Atoi(fields[12])
		zstdHigh, _ := strconv.Atoi(fields[13])
		flate4k, _ := strconv.Atoi(fields[14])
		flate8k, _ := strconv.Atoi(fields[15])
		item := row{
			impl: fields[0], fs: fields[1], region: fields[2], class: fields[3], size: size, id: fields[5],
			payloadClass: fields[6], balancedCode: fields[7], balancedWire: balancedWire,
			networkCode: fields[9], networkWire: networkWire,
			zstd1: zstd1, zstd3: zstd3, zstdHigh: zstdHigh, flate4k: flate4k, flate8k: flate8k,
		}
		if len(fields) >= 19 {
			item.zstd1Ns, _ = strconv.Atoi(fields[16])
			item.zstd3Ns, _ = strconv.Atoi(fields[17])
			item.zstdHighNs, _ = strconv.Atoi(fields[18])
		}
		if len(fields) == 20 {
			item.feature = fields[19]
		}
		rows = append(rows, item)
	}
	return rows, scanner.Err()
}

func exitErr(err error) {
	fmt.Fprintln(os.Stderr, err)
	os.Exit(1)
}
