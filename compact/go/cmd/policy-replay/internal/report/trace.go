package report

import (
	"bufio"
	"fmt"
	"os"
	"strconv"
	"strings"
	"yumedisk/compact/internal/experiment"
)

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
func BuildTrace(sides []string, rowsBySide map[string][]Row, decodeNS int64, holdout float64, tracePath string, b1, b2 float64) (string, error) {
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
		policy := experiment.NewAdaptivePolicy()
		seedAdaptivePolicy(policy, buckets)

		poolByClassSize := map[string][]Row{}
		poolBySize := map[string][]Row{}
		for _, item := range validate {
			sizeKey := strconv.Itoa(item.size)
			poolBySize[sizeKey] = append(poolBySize[sizeKey], item)
			classKey := item.content + "|" + sizeKey
			poolByClassSize[classKey] = append(poolByClassSize[classKey], item)
		}
		pick := func(entry traceEntry, index int) (Row, bool) {
			class, ok := tracePhaseClass[entry.phase]
			if ok {
				if pool := poolByClassSize[class+"|"+strconv.Itoa(entry.length)]; len(pool) > 0 {
					return pool[index%len(pool)], true
				}
			}
			pool := poolBySize[strconv.Itoa(entry.length)]
			if len(pool) == 0 {
				return Row{}, false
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
