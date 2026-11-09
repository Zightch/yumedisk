// policy-replay 读 corpus-measure 写出的 19 列 TSV，算静态成本表和策略后悔。
//
// 这个工具只回答两个问题：
//   - 每个桶按最小最大后悔值选一个码，和 oracle、by-len 差多少；
//   - 每个桶每个码的盈亏平衡带宽 B* 是多少。
//
// 它不编码，也不改 wire；同一份 TSV 两次运行给出同一份表。
package main

import (
	"bufio"
	"flag"
	"fmt"
	"hash/fnv"
	"math"
	"os"
	"sort"
	"strconv"
	"strings"

	"yumedisk/compact"
)

const (
	codeRaw = iota
	codeZ1
	codeZ2
	codeZ3
	codeFlate4
	codeFlate8
	codeSolid
)

var bandwidths = []float64{1, 0.1, 0.02}
var bandwidthLabels = []string{"1Gbps", "100Mbps", "20Mbps"}

type row struct {
	side    string
	fs      string
	region  string
	content string
	payload string
	feature string
	id      string
	size    int
	z1      int
	z2      int
	z3      int
	flate4  int
	flate8  int
	z1ns    int64
	z2ns    int64
	z3ns    int64
}

type cand struct {
	name string
	id   int
}

var tCands = []cand{
	{"raw", codeRaw},
	{"zstd-1", codeZ1},
	{"zstd-3", codeZ2},
	{"zstd-high", codeZ3},
	{"solid-byte", codeSolid},
}

var wireCands = []cand{
	{"raw", codeRaw},
	{"zstd-1", codeZ1},
	{"zstd-3", codeZ2},
	{"zstd-high", codeZ3},
	{"flate-4k", codeFlate4},
	{"flate-8k", codeFlate8},
	{"solid-byte", codeSolid},
}

type bucket struct {
	key      string
	rows     []row
	complete []row
	chosenT  int
	chosenW  int
	bestAt   [3]int
	tMissing bool
}

type evalResult struct {
	t        float64
	wire     int
	encode   int
	fallback int
}

func main() {
	var tsvPaths string
	var outPath string
	var decodeNS int64
	var holdout float64
	var online bool
	var scenario string
	var b1 float64
	var b2 float64
	var tracePath string
	flag.StringVar(&tsvPaths, "tsv", "", "逗号分开的 corpus-measure TSV")
	flag.StringVar(&outPath, "out", "", "报告 TSV 路径；空则写 stdout")
	flag.Int64Var(&decodeNS, "decode-ns", 0, "每字节解码耗时（ns），默认 0 并标注")
	flag.Float64Var(&holdout, "holdout", 0.5, "按 id 稳定切分的验证集比例；0 表示全量回放")
	flag.BoolVar(&online, "online", false, "追加在线策略模拟")
	flag.StringVar(&scenario, "scenario", "bstep", "在线场景：bstep 或 phase")
	flag.Float64Var(&b1, "b1", 1, "在线场景的第一段带宽（Gbps）")
	flag.Float64Var(&b2, "b2", 0.02, "在线场景的第二段带宽（Gbps）")
	flag.StringVar(&tracePath, "trace", "", "真实 (phase, op, offset, length) trace；给了就按 trace 顺序回放")
	flag.Parse()
	if tsvPaths == "" {
		fmt.Fprintln(os.Stderr, "usage: policy-replay -tsv a.tsv,b.tsv [-out report.tsv]")
		os.Exit(2)
	}

	rowsBySide := map[string][]row{}
	for _, path := range strings.Split(tsvPaths, ",") {
		path = strings.TrimSpace(path)
		if path == "" {
			continue
		}
		rows, err := readTSV(path)
		if err != nil {
			fmt.Fprintf(os.Stderr, "policy-replay: %v\n", err)
			os.Exit(1)
		}
		for _, item := range rows {
			rowsBySide[item.side] = append(rowsBySide[item.side], item)
		}
	}
	if len(rowsBySide) == 0 {
		fmt.Fprintln(os.Stderr, "policy-replay: no rows")
		os.Exit(1)
	}

	sides := make([]string, 0, len(rowsBySide))
	for side := range rowsBySide {
		sides = append(sides, side)
	}
	sort.Strings(sides)

	report := buildReport(sides, rowsBySide, decodeNS, holdout)
	if tracePath != "" {
		traceReport, err := buildTraceReport(sides, rowsBySide, decodeNS, holdout, tracePath, b1, b2)
		if err != nil {
			fmt.Fprintln(os.Stderr, "policy-replay:", err)
			os.Exit(1)
		}
		report += traceReport
	} else if online {
		report += buildOnlineReport(sides, rowsBySide, decodeNS, holdout, scenario, b1, b2)
	}
	if outPath == "" {
		fmt.Print(report)
		return
	}
	if err := os.WriteFile(outPath, []byte(report), 0o644); err != nil {
		fmt.Fprintf(os.Stderr, "policy-replay: %v\n", err)
		os.Exit(1)
	}
}

func buildReport(sides []string, rowsBySide map[string][]row, decodeNS int64, holdout float64) string {
	var out strings.Builder
	out.WriteString("#meta\tdecode_ns_per_byte\t")
	out.WriteString(strconv.FormatInt(decodeNS, 10))
	out.WriteString("\tholdout\t")
	out.WriteString(fmt.Sprintf("%.2f", holdout))
	out.WriteString("\n")

	type policyLine struct {
		name string
		band int
		res  evalResult
	}
	type sideEval struct {
		lines  []policyLine
		byLen  map[int]evalResult
		oracle map[int]evalResult
	}

	for _, side := range sides {
		allRows := rowsBySide[side]
		train, validate := splitRows(allRows, holdout)
		buckets := buildBuckets(train, decodeNS)
		complete := make([]row, 0, len(validate))
		for _, item := range validate {
			if isComplete(item) {
				complete = append(complete, item)
			}
		}
		chooseStatic := func(item row) int {
			b, ok := buckets[item.bucket()]
			if !ok || b.tMissing {
				return codeRaw
			}
			return b.chosenT
		}
		chooseWire := func(item row) int {
			b, ok := buckets[item.bucket()]
			if !ok {
				return codeRaw
			}
			return b.chosenW
		}

		result := &sideEval{byLen: map[int]evalResult{}, oracle: map[int]evalResult{}}
		for band := range bandwidths {
			byLen := evalT(complete, byLenCode, bandwidths[band], decodeNS)
			oracle := evalT(complete, oracleCode(bandwidths[band], decodeNS), bandwidths[band], decodeNS)
			result.byLen[band] = byLen
			result.oracle[band] = oracle
			bestAt := map[string]int{}
			for key, b := range buckets {
				bestAt[key] = b.bestAt[band]
			}
			chooseBestAt := func(item row) int {
				if id, ok := bestAt[item.bucket()]; ok {
					return id
				}
				return codeRaw
			}
			for _, policy := range []struct {
				name   string
				choose func(row) int
			}{
				{"raw", func(row) int { return codeRaw }},
				{"by-len", byLenCode},
				{"static", chooseStatic},
				{"static-at-B", chooseBestAt},
				{"oracle", oracleCode(bandwidths[band], decodeNS)},
			} {
				result.lines = append(result.lines, policyLine{
					name: policy.name,
					band: band,
					res:  evalT(complete, policy.choose, bandwidths[band], decodeNS),
				})
			}
		}

		out.WriteString("#split\n")
		out.WriteString("side\ttrain\tvalidate\tvalidate_complete\n")
		fmt.Fprintf(&out, "%s\t%d\t%d\t%d\n", side, len(train), len(validate), len(complete))

		out.WriteString("#policy\n")
		out.WriteString("side\tpolicy\tbandwidth\tt_ns\tt_by_len\tt_oracle\twire_bytes\twire_by_len\twire_oracle\tencode\tfallback\trows\n")
		for _, line := range result.lines {
			byLen := result.byLen[line.band]
			oracle := result.oracle[line.band]
			fmt.Fprintf(&out, "%s\t%s\t%s\t%.0f\t%s\t%s\t%d\t%s\t%s\t%d\t%d\t%d\n",
				side, line.name, bandwidthLabels[line.band],
				line.res.t,
				ratio(line.res.t, byLen.t),
				ratio(line.res.t, oracle.t),
				line.res.wire,
				ratioInt(line.res.wire, byLen.wire),
				ratioInt(line.res.wire, oracle.wire),
				line.res.encode, line.res.fallback, len(complete))
		}

		wireByLen := evalWire(validate, byLenCode)
		wireOracle := evalWire(validate, oracleWireCode)
		wireStatic := evalWire(validate, chooseWire)
		wireRaw := evalWire(validate, func(row) int { return codeRaw })
		for _, line := range []struct {
			name string
			res  evalResult
		}{
			{"raw", wireRaw},
			{"by-len", wireByLen},
			{"static", wireStatic},
			{"oracle", wireOracle},
		} {
			fmt.Fprintf(&out, "%s\twire/%s\tall\t-\t-\t-\t%d\t%s\t%s\t%d\t%d\t%d\n",
				side, line.name, line.res.wire,
				ratioInt(line.res.wire, wireByLen.wire),
				ratioInt(line.res.wire, wireOracle.wire),
				line.res.encode, line.res.fallback, len(validate))
		}

		out.WriteString("#bucket\n")
		out.WriteString("side\tbucket\trows\tcomplete\tvalidate\tchosen_t\tchosen_wire\tbest_1g\tbest_100m\tbest_20m\n")
		keys := make([]string, 0, len(buckets))
		for key := range buckets {
			keys = append(keys, key)
		}
		sort.Strings(keys)
		validateCount := map[string]int{}
		for _, item := range validate {
			validateCount[item.bucket()]++
		}
		for _, key := range keys {
			b := buckets[key]
			chosenT := codeName(b.chosenT)
			if b.tMissing {
				chosenT = "-"
			}
			fmt.Fprintf(&out, "%s\t%s\t%d\t%d\t%d\t%s\t%s\t%s\t%s\t%s\n",
				side, key, len(b.rows), len(b.complete), validateCount[key], chosenT, codeName(b.chosenW),
				codeName(b.bestAt[0]), codeName(b.bestAt[1]), codeName(b.bestAt[2]))
		}

		out.WriteString("#arm\n")
		out.WriteString("side\tbucket\tcode\tmean_saving\tcpu_ns_per_byte\tb_star_gbps\tcost_1g\tcost_100m\tcost_20m\tchosen_t\tchosen_wire\n")
		for _, key := range keys {
			b := buckets[key]
			for _, c := range tCands {
				if !eligibleForBucket(b, c.id) {
					continue
				}
				saving, cpu, ok := bucketStats(b, c.id)
				costs := make([]string, len(bandwidths))
				for band := range bandwidths {
					costs[band] = "-"
					if mean, ok := bucketMeanCost(b, c.id, bandwidths[band], decodeNS); ok {
						costs[band] = fmt.Sprintf("%.1f", mean)
					}
				}
				fmt.Fprintf(&out, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n",
					side, key, c.name,
					percent(saving, ok),
					nanos(cpu, ok),
					bStar(saving, cpu, ok),
					costs[0], costs[1], costs[2],
					yesNo(c.id == b.chosenT && !b.tMissing),
					yesNo(c.id == b.chosenW))
			}
		}
	}

	return out.String()
}

type onlineEntry struct {
	item  row
	phase string
}

type onlinePhase struct {
	rows   int
	online float64
	static float64
	oracle float64
	codes  map[string]int
}

type onlineBucket struct {
	phase  string
	bucket string
	rows   int
	online float64
	static float64
	oracle float64
	codes  map[string]int
}

var onlinePhases = []string{"meta", "jpg", "pcm", "ttf", "text", "large", "other"}

func buildOnlineReport(sides []string, rowsBySide map[string][]row, decodeNS int64, holdout float64, scenario string, b1, b2 float64) string {
	var out strings.Builder
	out.WriteString("#online\n")
	out.WriteString("side\tscenario\trows\tt_online\tt_static\tt_oracle\tt_by_len\tonline_static\tonline_oracle\tonline_by_len\twire\tencode\tfallback\tswitches\texplorations\n")
	out.WriteString("#phase\n")
	out.WriteString("side\tphase\trows\tt_online\tt_static\tt_oracle\n")
	out.WriteString("#online-code\n")
	out.WriteString("side\tphase\tcode\tcount\n")
	out.WriteString("#online-bucket\n")
	out.WriteString("side\tphase\tbucket\trows\tt_online\tt_static\tt_oracle\tcodes\n")

	for _, side := range sides {
		train, validate := splitRows(rowsBySide[side], holdout)
		buckets := buildBuckets(train, decodeNS)
		policy := compact.NewAdaptivePolicy()
		seedAdaptivePolicy(policy, buckets)
		ordered := orderOnlineRows(validate, scenario)

		var totalOnline, totalStatic, totalOracle, totalByLen float64
		var wire, encode, fallback, switches int
		last := map[string]int{}
		phaseOrder := make([]string, 0, 8)
		phaseSeen := map[string]bool{}
		phaseStats := map[string]*onlinePhase{}
		bucketOrder := make([]string, 0, 64)
		bucketStats := map[string]*onlineBucket{}

		for index, entry := range ordered {
			item := entry.item
			trueB := b1
			if scenario == "bstep" && index >= len(ordered)/2 {
				trueB = b2
			}
			band := closestBand(trueB)
			key := item.bucket()

			code := chooseOnlineCode(policy, item, key)
			id := int(code)
			if !hasTiming(item, id) || !isValid(item, id) {
				id = codeRaw
			}
			body := effectiveBody(item, id)
			enc := encOf(item, id)
			cost, ok := costNS(item, id, trueB, decodeNS)
			if !ok {
				id = codeRaw
				body = item.size
				enc = 0
				cost, _ = costNS(item, codeRaw, trueB, decodeNS)
			}
			totalOnline += cost
			wire += body
			if id != codeRaw && id != codeSolid {
				encode++
			}
			if (id == codeZ1 || id == codeZ2 || id == codeZ3) && body == item.size {
				fallback++
			}
			if previous, ok := last[key]; ok && previous != id {
				switches++
			}
			last[key] = id

			staticCode := codeRaw
			if b, ok := buckets[key]; ok {
				staticCode = b.bestAt[band]
			}
			if !hasTiming(item, staticCode) || !isValid(item, staticCode) {
				staticCode = codeRaw
			}
			staticCost, _ := costNS(item, staticCode, trueB, decodeNS)
			totalStatic += staticCost

			oracle := oracleCode(trueB, decodeNS)(item)
			oracleCost, _ := costNS(item, oracle, trueB, decodeNS)
			totalOracle += oracleCost

			byLenID := byLenCode(item)
			if !hasTiming(item, byLenID) || !isValid(item, byLenID) {
				byLenID = codeRaw
			}
			byLenCost, _ := costNS(item, byLenID, trueB, decodeNS)
			totalByLen += byLenCost

			if item.payload != "solid-byte" {
				policy.ObserveWrite(body, simulatedBusyNS(body, trueB, index))
				policy.Observe(key, byte(id), item.size, body, enc)
			}

			phase := entry.phase
			if !phaseSeen[phase] {
				phaseSeen[phase] = true
				phaseOrder = append(phaseOrder, phase)
			}
			stats := phaseStats[phase]
			if stats == nil {
				stats = &onlinePhase{codes: map[string]int{}}
				phaseStats[phase] = stats
			}
			stats.rows++
			stats.online += cost
			stats.static += staticCost
			stats.oracle += oracleCost
			stats.codes[codeName(id)]++

			bucketKey := phase + "\t" + key
			bucketEntry := bucketStats[bucketKey]
			if bucketEntry == nil {
				bucketEntry = &onlineBucket{phase: phase, bucket: key, codes: map[string]int{}}
				bucketStats[bucketKey] = bucketEntry
				bucketOrder = append(bucketOrder, bucketKey)
			}
			bucketEntry.rows++
			bucketEntry.online += cost
			bucketEntry.static += staticCost
			bucketEntry.oracle += oracleCost
			bucketEntry.codes[codeName(id)]++
		}

		fmt.Fprintf(&out, "%s\t%s\t%d\t%.0f\t%.0f\t%.0f\t%.0f\t%s\t%s\t%s\t%d\t%d\t%d\t%d\t%d\n",
			side, scenario, len(ordered), totalOnline, totalStatic, totalOracle, totalByLen,
			ratio(totalOnline, totalStatic), ratio(totalOnline, totalOracle), ratio(totalOnline, totalByLen),
			wire, encode, fallback, switches, policy.Explorations())

		for _, phase := range phaseOrder {
			stats := phaseStats[phase]
			fmt.Fprintf(&out, "%s\t%s\t%d\t%.0f\t%.0f\t%.0f\n",
				side, phase, stats.rows, stats.online, stats.static, stats.oracle)
		}
		for _, phase := range phaseOrder {
			stats := phaseStats[phase]
			for _, code := range []string{"raw", "zstd-1", "zstd-3", "zstd-high", "solid-byte", "flate-4k", "flate-8k"} {
				if count := stats.codes[code]; count > 0 {
					fmt.Fprintf(&out, "%s\t%s\t%s\t%d\n", side, phase, code, count)
				}
			}
		}
		for _, bucketKey := range bucketOrder {
			entry := bucketStats[bucketKey]
			fmt.Fprintf(&out, "%s\t%s\t%s\t%d\t%.0f\t%.0f\t%.0f\t%s\n",
				side, entry.phase, entry.bucket, entry.rows,
				entry.online, entry.static, entry.oracle, formatOnlineCodes(entry.codes))
		}
	}
	return out.String()
}

type traceEntry struct {
	phase  string
	length int
}

func readTrace(path string) ([]traceEntry, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	var entries []traceEntry
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for scanner.Scan() {
		fields := strings.Split(scanner.Text(), "\t")
		if len(fields) < 4 {
			continue
		}
		length, err := strconv.Atoi(fields[3])
		if err != nil {
			return nil, err
		}
		entries = append(entries, traceEntry{phase: fields[0], length: length})
	}
	return entries, scanner.Err()
}

var tracePhaseClass = map[string]string{
	"meta": "meta",
	"jpg":  "jpg",
	"text": "text",
	"pcm":  "pcm",
}

// buildTraceReport 按真实 trace 的 (offset, length) 顺序回放；阶段标签只用来
// 从验证集挑同长度、同内容类的窗口，策略本身看不到阶段或来源类。
func buildTraceReport(sides []string, rowsBySide map[string][]row, decodeNS int64, holdout float64, tracePath string, b1, b2 float64) (string, error) {
	entries, err := readTrace(tracePath)
	if err != nil {
		return "", err
	}
	if len(entries) == 0 {
		return "", fmt.Errorf("trace %s is empty", tracePath)
	}

	var out strings.Builder
	out.WriteString("#trace\n")
	out.WriteString("side\tentries\tt_online\tt_static\tt_oracle\tonline_static\tonline_oracle\tfirst1k_oracle\tswitches\tworst_ratio\n")
	out.WriteString("#trace-phase\n")
	out.WriteString("side\tphase\trows\tt_online\tt_static\tt_oracle\tonline_static\tonline_oracle\tadapt_window\n")

	for _, side := range sides {
		train, validate := splitRows(rowsBySide[side], holdout)
		buckets := buildBuckets(train, decodeNS)
		policy := compact.NewAdaptivePolicy()
		seedAdaptivePolicy(policy, buckets)

		poolByClassSize := map[string][]row{}
		poolBySize := map[string][]row{}
		for _, item := range validate {
			sizeKey := strconv.Itoa(item.size)
			poolBySize[sizeKey] = append(poolBySize[sizeKey], item)
			classKey := item.content + "|" + sizeKey
			poolByClassSize[classKey] = append(poolByClassSize[classKey], item)
		}
		pick := func(entry traceEntry, index int) (row, bool) {
			class, ok := tracePhaseClass[entry.phase]
			if ok {
				if pool := poolByClassSize[class+"|"+strconv.Itoa(entry.length)]; len(pool) > 0 {
					return pool[index%len(pool)], true
				}
			}
			pool := poolBySize[strconv.Itoa(entry.length)]
			if len(pool) == 0 {
				return row{}, false
			}
			return pool[index%len(pool)], true
		}

		var totalOnline, totalStatic, totalOracle float64
		var firstOnline, firstOracle float64
		var switches int
		worst := 0.0
		last := map[string]int{}
		type phaseStat struct {
			online, static, oracle float64
			rows                   int
			adapt                  int
			window                 []float64
		}
		phaseStats := map[string]*phaseStat{}
		phaseOrder := []string{}

		for index, entry := range entries {
			item, ok := pick(entry, index)
			if !ok {
				continue
			}
			trueB := b1
			if index >= len(entries)/2 {
				trueB = b2
			}
			band := closestBand(trueB)
			key := item.bucket()

			code := chooseOnlineCode(policy, item, key)
			id := int(code)
			if !hasTiming(item, id) || !isValid(item, id) {
				id = codeRaw
			}
			body := effectiveBody(item, id)
			enc := encOf(item, id)
			cost, ok := costNS(item, id, trueB, decodeNS)
			if !ok {
				id = codeRaw
				body = item.size
				enc = 0
				cost, _ = costNS(item, codeRaw, trueB, decodeNS)
			}
			if previous, ok := last[key]; ok && previous != id {
				switches++
			}
			last[key] = id

			staticCode := codeRaw
			if b, ok := buckets[key]; ok {
				staticCode = b.bestAt[band]
			}
			if !hasTiming(item, staticCode) || !isValid(item, staticCode) {
				staticCode = codeRaw
			}
			staticCost, _ := costNS(item, staticCode, trueB, decodeNS)
			oracle := oracleCode(trueB, decodeNS)(item)
			oracleCost, _ := costNS(item, oracle, trueB, decodeNS)

			totalOnline += cost
			totalStatic += staticCost
			totalOracle += oracleCost
			if index < 1000 {
				firstOnline += cost
				firstOracle += oracleCost
			}
			if oracleCost > 0 && cost/oracleCost > worst {
				worst = cost / oracleCost
			}
			if item.payload != "solid-byte" {
				policy.ObserveWrite(body, simulatedBusyNS(body, trueB, index))
				policy.Observe(key, byte(id), item.size, body, enc)
			}

			stats := phaseStats[entry.phase]
			if stats == nil {
				stats = &phaseStat{adapt: -1}
				phaseStats[entry.phase] = stats
				phaseOrder = append(phaseOrder, entry.phase)
			}
			stats.rows++
			stats.online += cost
			stats.static += staticCost
			stats.oracle += oracleCost
			if stats.adapt < 0 && stats.rows > 20 && oracleCost > 0 {
				stats.window = append(stats.window, cost/oracleCost)
				if len(stats.window) > 20 {
					stats.window = stats.window[1:]
				}
				if len(stats.window) == 20 {
					sum := 0.0
					for _, value := range stats.window {
						sum += value
					}
					if sum/20 <= 1.05 {
						stats.adapt = stats.rows
					}
				}
			}
		}

		fmt.Fprintf(&out, "%s\t%d\t%.0f\t%.0f\t%.0f\t%s\t%s\t%s\t%d\t%.3f\n",
			side, len(entries), totalOnline, totalStatic, totalOracle,
			ratio(totalOnline, totalStatic), ratio(totalOnline, totalOracle),
			ratio(firstOnline, firstOracle), switches, worst)
		for _, phase := range phaseOrder {
			stats := phaseStats[phase]
			fmt.Fprintf(&out, "%s\t%s\t%d\t%.0f\t%.0f\t%.0f\t%s\t%s\t%d\n",
				side, phase, stats.rows, stats.online, stats.static, stats.oracle,
				ratio(stats.online, stats.static), ratio(stats.online, stats.oracle), stats.adapt)
		}
	}
	return out.String(), nil
}

func formatOnlineCodes(codes map[string]int) string {
	order := []string{"raw", "zstd-1", "zstd-3", "zstd-high", "solid-byte", "flate-4k", "flate-8k"}
	parts := make([]string, 0, len(codes))
	for _, code := range order {
		if count := codes[code]; count > 0 {
			parts = append(parts, fmt.Sprintf("%s:%d", code, count))
		}
	}
	return strings.Join(parts, ",")
}

func seedAdaptivePolicy(policy *compact.AdaptivePolicy, buckets map[string]*bucket) {
	codes := []struct {
		code byte
		id   int
	}{
		{compact.CodecZstd1, codeZ1},
		{compact.CodecZstd3, codeZ2},
		{compact.CodecZstdHigh, codeZ3},
	}
	for _, b := range buckets {
		for _, c := range codes {
			saving, cpu, ok := bucketStats(b, c.id)
			if ok && cpu > 0 {
				policy.Seed(b.key, c.code, saving, cpu, 8)
			}
		}
	}
}

func orderOnlineRows(rows []row, scenario string) []onlineEntry {
	entries := make([]onlineEntry, 0, len(rows))
	if scenario == "phase" {
		for _, item := range rows {
			entries = append(entries, onlineEntry{item: item, phase: phaseLabel(item)})
		}
		sort.SliceStable(entries, func(i, j int) bool {
			return phaseRank(entries[i].item) < phaseRank(entries[j].item)
		})
		return entries
	}
	half := len(rows) / 2
	for index, item := range rows {
		phase := "first"
		if index >= half {
			phase = "second"
		}
		entries = append(entries, onlineEntry{item: item, phase: phase})
	}
	return entries
}

func phaseRank(item row) int {
	if item.content == "meta" {
		return 0
	}
	switch item.content {
	case "jpg":
		return 1
	case "pcm":
		return 2
	case "ttf":
		return 3
	case "text":
		return 4
	case "large":
		return 5
	}
	return 6
}

func phaseLabel(item row) string {
	return onlinePhases[phaseRank(item)]
}

func chooseOnlineCode(policy *compact.AdaptivePolicy, item row, key string) byte {
	if item.payload == "solid-byte" {
		return byte(codeSolid)
	}
	return policy.Choose(key, item.size)
}

func simulatedBusyNS(bytes int, gbps float64, index int) int64 {
	if bytes <= 0 || gbps <= 0 {
		return 1
	}
	modulation := 1 + 0.02*math.Sin(float64(index)*0.7)
	ns := 8 * float64(bytes) / (gbps * modulation)
	if ns < 1 {
		return 1
	}
	return int64(ns)
}

func closestBand(gbps float64) int {
	if gbps <= 0 {
		return 0
	}
	best := 0
	bestDiff := math.Inf(1)
	for index, candidate := range bandwidths {
		diff := math.Abs(math.Log(gbps / candidate))
		if diff < bestDiff {
			bestDiff = diff
			best = index
		}
	}
	return best
}

func buildBuckets(rows []row, decodeNS int64) map[string]*bucket {
	buckets := map[string]*bucket{}
	for _, item := range rows {
		key := item.bucket()
		b, ok := buckets[key]
		if !ok {
			b = &bucket{key: key}
			buckets[key] = b
		}
		b.rows = append(b.rows, item)
		if isComplete(item) {
			b.complete = append(b.complete, item)
		}
	}
	for _, b := range buckets {
		b.chosenT = chooseT(b, decodeNS)
		b.chosenW = chooseWire(b)
		for band := range bandwidths {
			b.bestAt[band] = bestCandidateAt(b, decodeNS, bandwidths[band])
		}
	}
	return buckets
}

func isComplete(item row) bool {
	return item.z1ns > 0 && item.z2ns > 0 && item.z3ns > 0 && item.size > 0
}

func (r row) bucket() string {
	return r.payload + "|" + r.feature + "|" + strconv.Itoa(r.size)
}

func codeName(id int) string {
	for _, c := range wireCands {
		if c.id == id {
			return c.name
		}
	}
	return "?"
}

func bodyOf(r row, id int) int {
	switch id {
	case codeRaw:
		return r.size
	case codeZ1:
		return r.z1
	case codeZ2:
		return r.z2
	case codeZ3:
		return r.z3
	case codeFlate4:
		return r.flate4
	case codeFlate8:
		return r.flate8
	case codeSolid:
		return 1
	}
	return -1
}

func encOf(r row, id int) int64 {
	switch id {
	case codeZ1:
		return r.z1ns
	case codeZ2:
		return r.z2ns
	case codeZ3:
		return r.z3ns
	}
	return 0
}

func hasTiming(r row, id int) bool {
	switch id {
	case codeZ1:
		return r.z1ns > 0
	case codeZ2:
		return r.z2ns > 0
	case codeZ3:
		return r.z3ns > 0
	}
	return true
}

func isValid(r row, id int) bool {
	if id == codeSolid {
		return r.payload == "solid-byte"
	}
	if r.payload == "solid-byte" {
		return id == codeRaw
	}
	return true
}

func minSavings(size int) int {
	percent := (size*5 + 99) / 100
	if percent < 64 {
		return 64
	}
	return percent
}

func effectiveBody(r row, id int) int {
	if id == codeSolid {
		return 1
	}
	if id == codeRaw {
		return r.size
	}
	body := bodyOf(r, id)
	if body <= 0 {
		return r.size
	}
	if r.size-body >= minSavings(r.size) {
		return body
	}
	return r.size
}

func costNS(r row, id int, gbps float64, decodeNS int64) (float64, bool) {
	if !isValid(r, id) || !hasTiming(r, id) {
		return 0, false
	}
	body := effectiveBody(r, id)
	decode := int64(0)
	switch id {
	case codeZ1, codeZ2, codeZ3, codeFlate4, codeFlate8:
		decode = decodeNS * int64(r.size)
	}
	cost := float64(encOf(r, id) + decode)
	cost += 8 * float64(body) / gbps
	return cost, true
}

func byLenCode(r row) int {
	if r.payload == "solid-byte" {
		return codeSolid
	}
	if r.size < 1024 {
		return codeRaw
	}
	if r.size < 4096 {
		return codeZ1
	}
	return codeZ2
}

func oracleCode(gbps float64, decodeNS int64) func(row) int {
	return func(r row) int {
		best := codeRaw
		bestCost, _ := costNS(r, codeRaw, gbps, decodeNS)
		for _, c := range tCands {
			cost, ok := costNS(r, c.id, gbps, decodeNS)
			if !ok {
				continue
			}
			if cost < bestCost {
				bestCost = cost
				best = c.id
			}
		}
		return best
	}
}

func oracleWireCode(r row) int {
	best := codeRaw
	bestBody := effectiveBody(r, codeRaw)
	for _, c := range wireCands {
		if !isValid(r, c.id) {
			continue
		}
		if body := effectiveBody(r, c.id); body < bestBody {
			bestBody = body
			best = c.id
		}
	}
	return best
}

func evalT(rows []row, choose func(row) int, gbps float64, decodeNS int64) evalResult {
	var result evalResult
	for _, item := range rows {
		id := choose(item)
		if !isValid(item, id) {
			id = codeRaw
		}
		cost, ok := costNS(item, id, gbps, decodeNS)
		if !ok {
			continue
		}
		result.t += cost
		result.wire += effectiveBody(item, id)
		if id != codeRaw && id != codeSolid {
			result.encode++
		}
		if (id == codeZ1 || id == codeZ2 || id == codeZ3) && effectiveBody(item, id) == item.size {
			result.fallback++
		}
	}
	return result
}

func evalWire(rows []row, choose func(row) int) evalResult {
	var result evalResult
	for _, item := range rows {
		id := choose(item)
		if !isValid(item, id) {
			id = codeRaw
		}
		result.wire += effectiveBody(item, id)
		if id != codeRaw && id != codeSolid {
			result.encode++
		}
		if (id == codeZ1 || id == codeZ2 || id == codeZ3) && effectiveBody(item, id) == item.size {
			result.fallback++
		}
	}
	return result
}

func eligibleForBucket(b *bucket, id int) bool {
	if len(b.complete) == 0 {
		return false
	}
	for _, item := range b.complete {
		if !isValid(item, id) || !hasTiming(item, id) {
			return false
		}
	}
	return true
}

func bucketMeanCost(b *bucket, id int, gbps float64, decodeNS int64) (float64, bool) {
	if !eligibleForBucket(b, id) {
		return 0, false
	}
	var total float64
	for _, item := range b.complete {
		cost, ok := costNS(item, id, gbps, decodeNS)
		if !ok {
			return 0, false
		}
		total += cost
	}
	return total / float64(len(b.complete)), true
}

func bucketStats(b *bucket, id int) (saving, cpu float64, ok bool) {
	if !eligibleForBucket(b, id) {
		return 0, 0, false
	}
	for _, item := range b.complete {
		body := effectiveBody(item, id)
		saving += float64(item.size-body) / float64(item.size)
		cpu += float64(encOf(item, id)) / float64(item.size)
	}
	n := float64(len(b.complete))
	return saving / n, cpu / n, true
}

func bestCandidateAt(b *bucket, decodeNS int64, gbps float64) int {
	best := codeRaw
	bestCost := math.Inf(1)
	for _, c := range tCands {
		value, ok := bucketMeanCost(b, c.id, gbps, decodeNS)
		if !ok {
			continue
		}
		if value < bestCost {
			bestCost = value
			best = c.id
		}
	}
	return best
}

func chooseT(b *bucket, decodeNS int64) int {
	if len(b.complete) == 0 {
		b.tMissing = true
		return codeRaw
	}
	type candidate struct {
		id     int
		maxReg float64
		cost0  float64
	}
	var candidates []candidate
	for _, c := range tCands {
		mean := make([]float64, len(bandwidths))
		eligible := true
		for band := range bandwidths {
			value, ok := bucketMeanCost(b, c.id, bandwidths[band], decodeNS)
			if !ok {
				eligible = false
				break
			}
			mean[band] = value
		}
		if !eligible {
			continue
		}
		maxReg := 0.0
		for band := range bandwidths {
			best := math.Inf(1)
			for _, other := range tCands {
				value, ok := bucketMeanCost(b, other.id, bandwidths[band], decodeNS)
				if ok && value < best {
					best = value
				}
			}
			if best > 0 {
				reg := mean[band]/best - 1
				if reg > maxReg {
					maxReg = reg
				}
			}
		}
		candidates = append(candidates, candidate{id: c.id, maxReg: maxReg, cost0: mean[0]})
	}
	if len(candidates) == 0 {
		b.tMissing = true
		return codeRaw
	}
	sort.SliceStable(candidates, func(i, j int) bool {
		if candidates[i].maxReg != candidates[j].maxReg {
			return candidates[i].maxReg < candidates[j].maxReg
		}
		if candidates[i].cost0 != candidates[j].cost0 {
			return candidates[i].cost0 < candidates[j].cost0
		}
		return candidates[i].id < candidates[j].id
	})
	return candidates[0].id
}

func chooseWire(b *bucket) int {
	bestID := codeRaw
	best := math.Inf(1)
	for _, c := range wireCands {
		eligible := true
		var total float64
		for _, item := range b.rows {
			if !isValid(item, c.id) {
				eligible = false
				break
			}
			total += float64(effectiveBody(item, c.id))
		}
		if !eligible {
			continue
		}
		mean := total / float64(len(b.rows))
		if mean < best {
			best = mean
			bestID = c.id
		}
	}
	return bestID
}

func splitRows(rows []row, holdout float64) (train, validate []row) {
	if holdout <= 0 {
		return rows, rows
	}
	if holdout >= 1 {
		return nil, rows
	}
	for _, item := range rows {
		hash := fnv.New32a()
		_, _ = hash.Write([]byte(item.fs + "|" + item.region + "|" + item.id))
		if float64(hash.Sum32()%1000)/1000 < holdout {
			validate = append(validate, item)
		} else {
			train = append(train, item)
		}
	}
	return train, validate
}

func readTSV(path string) ([]row, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()

	var rows []row
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	lineNo := 0
	for scanner.Scan() {
		lineNo++
		line := strings.TrimSpace(scanner.Text())
		if line == "" {
			continue
		}
		fields := strings.Split(line, "\t")
		if len(fields) != 20 {
			return nil, fmt.Errorf("%s:%d has %d columns, want 20", path, lineNo, len(fields))
		}
		if fields[0] == "impl" && fields[1] == "fs" {
			continue
		}
		item, err := parseRow(fields)
		if err != nil {
			return nil, fmt.Errorf("%s:%d: %w", path, lineNo, err)
		}
		rows = append(rows, item)
	}
	if err := scanner.Err(); err != nil {
		return nil, err
	}
	return rows, nil
}

func parseRow(fields []string) (row, error) {
	size, err := strconv.Atoi(fields[4])
	if err != nil {
		return row{}, fmt.Errorf("size: %w", err)
	}
	z1, err := strconv.Atoi(fields[11])
	if err != nil {
		return row{}, fmt.Errorf("zstd1: %w", err)
	}
	z2, err := strconv.Atoi(fields[12])
	if err != nil {
		return row{}, fmt.Errorf("zstd3: %w", err)
	}
	z3, err := strconv.Atoi(fields[13])
	if err != nil {
		return row{}, fmt.Errorf("zstd_high: %w", err)
	}
	flate4, err := strconv.Atoi(fields[14])
	if err != nil {
		return row{}, fmt.Errorf("flate4k: %w", err)
	}
	flate8, err := strconv.Atoi(fields[15])
	if err != nil {
		return row{}, fmt.Errorf("flate8k: %w", err)
	}
	z1ns, err := strconv.ParseInt(fields[16], 10, 64)
	if err != nil {
		return row{}, fmt.Errorf("zstd1_ns: %w", err)
	}
	z2ns, err := strconv.ParseInt(fields[17], 10, 64)
	if err != nil {
		return row{}, fmt.Errorf("zstd3_ns: %w", err)
	}
	z3ns, err := strconv.ParseInt(fields[18], 10, 64)
	if err != nil {
		return row{}, fmt.Errorf("zstd_high_ns: %w", err)
	}
	return row{
		side:    fields[0],
		fs:      fields[1],
		region:  fields[2],
		content: fields[3],
		payload: fields[6],
		feature: fields[19],
		id:      fields[5],
		size:    size,
		z1:      z1,
		z2:      z2,
		z3:      z3,
		flate4:  flate4,
		flate8:  flate8,
		z1ns:    z1ns,
		z2ns:    z2ns,
		z3ns:    z3ns,
	}, nil
}

func ratio(value, base float64) string {
	if base == 0 {
		return "-"
	}
	return fmt.Sprintf("%.4f", value/base)
}

func ratioInt(value, base int) string {
	if base == 0 {
		return "-"
	}
	return fmt.Sprintf("%.4f", float64(value)/float64(base))
}

func percent(value float64, ok bool) string {
	if !ok {
		return "-"
	}
	return fmt.Sprintf("%.4f", value)
}

func nanos(value float64, ok bool) string {
	if !ok || math.IsNaN(value) {
		return "-"
	}
	return fmt.Sprintf("%.2f", value)
}

func bStar(saving, cpu float64, ok bool) string {
	if !ok || cpu <= 0 || saving <= 0 {
		return "-"
	}
	return fmt.Sprintf("%.3f", 8*saving/cpu)
}

func yesNo(value bool) string {
	if value {
		return "yes"
	}
	return "no"
}
