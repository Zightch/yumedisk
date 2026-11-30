// table-freeze 从 20 列 TSV 生成冻结静态表：
//
//	go/static_table.go
//	rust/src/policy/static_table.rs
//
// 桶键是 `payload_class|feature|size`，只用发送端在运行时算得出来的字段。
// 每桶给出 1 Gbps / 100 Mbps / 20 Mbps 三列的码和最小最大后悔兜底码。
// 解码耗时按 1 ns/byte 估值；生成后表不可改，版本 2 定稿时直接使用。
//
// Go 侧同时保留两侧的表（`StaticCodeRust` 用于跨侧复算），Rust 侧没有
// 对应入口，只写本侧的表。
package main

import (
	"bufio"
	"flag"
	"fmt"
	"math"
	"os"
	"sort"
	"strconv"
	"strings"
)

const decodeNS = 1

var bands = []float64{1, 0.1, 0.02}

type row struct {
	side    string
	payload string
	feature string
	size    int
	z1      int
	z2      int
	z3      int
	n1      int64
	n2      int64
	n3      int64
}

type entry struct {
	payload  string
	feature  string
	size     int
	codes    [3]string
	fallback string
}

func main() {
	tsvs := flag.String("tsv", "", "逗号分开的 20 列 TSV")
	goOut := flag.String("go-out", "", "生成 Go 文件")
	rustOut := flag.String("rust-out", "", "生成 Rust 文件")
	flag.Parse()
	if *tsvs == "" || *goOut == "" || *rustOut == "" {
		fmt.Fprintln(os.Stderr, "usage: table-freeze -tsv a.tsv,b.tsv -go-out static_table.go -rust-out static_table.rs")
		os.Exit(2)
	}

	bySide := map[string][]row{}
	for _, path := range strings.Split(*tsvs, ",") {
		rows, err := readRows(strings.TrimSpace(path))
		if err != nil {
			panic(err)
		}
		for _, item := range rows {
			bySide[item.side] = append(bySide[item.side], item)
		}
	}
	if len(bySide) == 0 {
		panic("no rows")
	}

	sides := make([]string, 0, len(bySide))
	for side := range bySide {
		sides = append(sides, side)
	}
	sort.Strings(sides)

	if err := os.WriteFile(*goOut, []byte(goSource(sides, bySide)), 0o644); err != nil {
		panic(err)
	}
	if err := os.WriteFile(*rustOut, []byte(rustSource(sides, bySide)), 0o644); err != nil {
		panic(err)
	}
	for _, side := range sides {
		fmt.Printf("%s: %d buckets\n", side, len(buildEntries(bySide[side])))
	}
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
		if len(fields) != 20 {
			return nil, fmt.Errorf("%s has %d columns, want 20", path, len(fields))
		}
		size, _ := strconv.Atoi(fields[4])
		// 传输层把业务上限从 60 KiB 提到 64 KiB；冻结表沿用 60 KiB 语料，
		// 但把最后一个长度档统一命名到 65536。
		if size == 61440 {
			size = 65536
		}
		z1, _ := strconv.Atoi(fields[11])
		z2, _ := strconv.Atoi(fields[12])
		z3, _ := strconv.Atoi(fields[13])
		n1, _ := strconv.ParseInt(fields[16], 10, 64)
		n2, _ := strconv.ParseInt(fields[17], 10, 64)
		n3, _ := strconv.ParseInt(fields[18], 10, 64)
		rows = append(rows, row{
			side:    fields[0],
			payload: fields[6],
			feature: fields[19],
			size:    size,
			z1:      z1,
			z2:      z2,
			z3:      z3,
			n1:      n1,
			n2:      n2,
			n3:      n3,
		})
	}
	return rows, scanner.Err()
}

func buildEntries(rows []row) []entry {
	type bucket struct {
		payload string
		feature string
		size    int
		rows    []row
	}
	buckets := map[string]*bucket{}
	for _, item := range rows {
		if !complete(item) {
			continue
		}
		key := fmt.Sprintf("%s|%s|%d", item.payload, item.feature, item.size)
		b, ok := buckets[key]
		if !ok {
			b = &bucket{payload: item.payload, feature: item.feature, size: item.size}
			buckets[key] = b
		}
		b.rows = append(b.rows, item)
	}

	keys := make([]string, 0, len(buckets))
	for key := range buckets {
		keys = append(keys, key)
	}
	sort.Strings(keys)

	entries := make([]entry, 0, len(keys))
	for _, key := range keys {
		b := buckets[key]
		item := entry{payload: b.payload, feature: b.feature, size: b.size}
		for band := range bands {
			item.codes[band] = bestCode(b.rows, bands[band])
		}
		item.fallback = minimaxCode(b.rows)
		entries = append(entries, item)
	}
	return entries
}

func bestCode(rows []row, gbps float64) string {
	best := "raw"
	bestCost := math.Inf(1)
	for _, code := range []string{"raw", "zstd1", "zstd3", "zstdhigh", "solid"} {
		value, ok := meanCost(rows, code, gbps)
		if !ok {
			continue
		}
		if value < bestCost {
			bestCost = value
			best = code
		}
	}
	return best
}

func minimaxCode(rows []row) string {
	codes := []string{"raw", "zstd1", "zstd3", "zstdhigh", "solid"}
	type candidate struct {
		code   string
		maxReg float64
		cost0  float64
	}
	var candidates []candidate
	for _, code := range codes {
		means := make([]float64, len(bands))
		eligible := true
		for band := range bands {
			value, ok := meanCost(rows, code, bands[band])
			if !ok {
				eligible = false
				break
			}
			means[band] = value
		}
		if !eligible {
			continue
		}
		maxReg := 0.0
		for band := range bands {
			best := math.Inf(1)
			for _, other := range codes {
				value, ok := meanCost(rows, other, bands[band])
				if ok && value < best {
					best = value
				}
			}
			if best > 0 {
				if reg := means[band]/best - 1; reg > maxReg {
					maxReg = reg
				}
			}
		}
		candidates = append(candidates, candidate{code: code, maxReg: maxReg, cost0: means[0]})
	}
	if len(candidates) == 0 {
		return "raw"
	}
	sort.SliceStable(candidates, func(i, j int) bool {
		if candidates[i].maxReg != candidates[j].maxReg {
			return candidates[i].maxReg < candidates[j].maxReg
		}
		if candidates[i].cost0 != candidates[j].cost0 {
			return candidates[i].cost0 < candidates[j].cost0
		}
		return candidates[i].code < candidates[j].code
	})
	return candidates[0].code
}

func meanCost(rows []row, code string, gbps float64) (float64, bool) {
	var total float64
	for _, item := range rows {
		cost, ok := costNS(item, code, gbps)
		if !ok {
			return 0, false
		}
		total += cost
	}
	return total / float64(len(rows)), true
}

func costNS(item row, code string, gbps float64) (float64, bool) {
	if !valid(item, code) || !hasTiming(item, code) {
		return 0, false
	}
	body := effectiveBody(item, code)
	decode := 0.0
	if code == "zstd1" || code == "zstd3" || code == "zstdhigh" {
		decode = float64(decodeNS * item.size)
	}
	encode := 0.0
	switch code {
	case "zstd1":
		encode = float64(item.n1)
	case "zstd3":
		encode = float64(item.n2)
	case "zstdhigh":
		encode = float64(item.n3)
	}
	return encode + decode + 8*float64(body)/gbps, true
}

func effectiveBody(item row, code string) int {
	switch code {
	case "raw":
		return item.size
	case "solid":
		return 1
	case "zstd1", "zstd3", "zstdhigh":
	default:
		return item.size
	}
	body := 0
	switch code {
	case "zstd1":
		body = item.z1
	case "zstd3":
		body = item.z2
	case "zstdhigh":
		body = item.z3
	}
	if body <= 0 {
		return item.size
	}
	if item.size-body >= minSavings(item.size) {
		return body
	}
	return item.size
}

func minSavings(size int) int {
	floor := (size*5 + 99) / 100
	if floor < 64 {
		return 64
	}
	return floor
}

func valid(item row, code string) bool {
	if code == "solid" {
		return item.payload == "solid-byte"
	}
	if item.payload == "solid-byte" {
		return code == "raw"
	}
	return true
}

func hasTiming(item row, code string) bool {
	switch code {
	case "zstd1":
		return item.n1 > 0
	case "zstd3":
		return item.n2 > 0
	case "zstdhigh":
		return item.n3 > 0
	}
	return true
}

func complete(item row) bool {
	return item.n1 > 0 && item.n2 > 0 && item.n3 > 0 && item.size > 0
}

func goSource(sides []string, bySide map[string][]row) string {
	var out strings.Builder
	out.WriteString("// Code generated by cmd/table-freeze; DO NOT EDIT.\n\npackage compact\n\n")
	out.WriteString("// 冻结静态表：桶键是 payload|feature|size，每桶三列带宽和一个兜底码。\n")
	out.WriteString("// 解码耗时按 1 ns/byte 估值；生成后不可修改。\n")
	out.WriteString("type staticTableEntry struct {\n")
	out.WriteString("\tpayload  PayloadClass\n\tfeature  FeatureClass\n\tsize     int\n")
	out.WriteString("\tcode     [3]byte\n\tfallback byte\n}\n\n")
	for _, side := range sides {
		entries := buildEntries(bySide[side])
		name := "staticTable" + strings.Title(side)
		fmt.Fprintf(&out, "var %s = []staticTableEntry{\n", name)
		for _, item := range entries {
			fmt.Fprintf(&out, "\t{payload: %s, feature: %s, size: %d, code: [3]byte{%s, %s, %s}, fallback: %s},\n",
				goConst("PayloadClass", item.payload), goConst("FeatureClass", item.feature), item.size,
				goCode(item.codes[0]), goCode(item.codes[1]), goCode(item.codes[2]), goCode(item.fallback))
		}
		out.WriteString("}\n\n")
	}
	return out.String()
}

func rustSource(sides []string, bySide map[string][]row) string {
	var out strings.Builder
	out.WriteString("// Code generated by cmd/table-freeze; DO NOT EDIT.\n\n")
	out.WriteString("use crate::codec::Codec;\n\n")
	out.WriteString("/// 冻结静态表：桶键是 payload|feature|size，每桶三列带宽和一个兜底码。\n")
	out.WriteString("pub struct StaticTableEntry {\n")
	out.WriteString("    pub payload: &'static str,\n    pub feature: &'static str,\n    pub size: usize,\n")
	out.WriteString("    pub code: [Codec; 3],\n    pub fallback: Codec,\n}\n\n")
	// Rust 侧没有跨侧查表入口，只写本侧的表；没有 RUST 行时退回写全部，
	// 保证单独喂一份 TSV 也能生成可用文件。
	emit := make([]string, 0, 1)
	for _, side := range sides {
		if strings.EqualFold(side, "rust") {
			emit = append(emit, side)
		}
	}
	if len(emit) == 0 {
		emit = sides
	}
	for _, side := range emit {
		entries := buildEntries(bySide[side])
		name := "STATIC_TABLE_" + strings.ToUpper(side)
		fmt.Fprintf(&out, "pub static %s: &[StaticTableEntry] = &[\n", name)
		for _, item := range entries {
			fmt.Fprintf(&out, "    StaticTableEntry { payload: \"%s\", feature: \"%s\", size: %d, code: [%s, %s, %s], fallback: %s },\n",
				item.payload, item.feature, item.size,
				rustCode(item.codes[0]), rustCode(item.codes[1]), rustCode(item.codes[2]), rustCode(item.fallback))
		}
		out.WriteString("];\n\n")
	}
	return out.String()
}

func goConst(kind, label string) string {
	if kind == "PayloadClass" {
		return map[string]string{
			"empty":          "ClassEmpty",
			"solid-byte":     "ClassSolidByte",
			"incompressible": "ClassIncompressible",
			"sparse":         "ClassSparse",
			"structured":     "ClassStructured",
			"text":           "ClassText",
		}[label]
	}
	return map[string]string{
		"table-hot":   "FeatureTableHot",
		"table-cold":  "FeatureTableCold",
		"audio-low":   "FeatureAudioLow",
		"audio-high":  "FeatureAudioHigh",
		"repeat-high": "FeatureRepeatHigh",
		"repeat-low":  "FeatureRepeatLow",
		"dense-vhot":  "FeatureDenseVHot",
		"dense-hot":   "FeatureDenseHot",
		"dense-cold":  "FeatureDenseCold",
	}[label]
}

func goCode(code string) string {
	switch code {
	case "zstd1":
		return "CodecZstd1"
	case "zstd3":
		return "CodecZstd3"
	case "zstdhigh":
		return "CodecZstdHigh"
	case "solid":
		return "CodecSolidByte"
	default:
		return "CodecRaw"
	}
}

func rustCode(code string) string {
	switch code {
	case "zstd1":
		return "Codec::Zstd1"
	case "zstd3":
		return "Codec::Zstd3"
	case "zstdhigh":
		return "Codec::ZstdHigh"
	case "solid":
		return "Codec::SolidByte"
	default:
		return "Codec::Raw"
	}
}
