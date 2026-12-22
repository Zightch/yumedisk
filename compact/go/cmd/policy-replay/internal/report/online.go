package report

import (
	"fmt"
	"math"
	"sort"
	"strings"
	"yumedisk/compact"
	"yumedisk/compact/internal/experiment"
)

type onlineEntry struct {
	item  Row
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

func BuildOnline(sides []string, rowsBySide map[string][]Row, decodeNS int64, holdout float64, scenario string, b1, b2 float64) string {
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
		policy := experiment.NewAdaptivePolicy()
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

func seedAdaptivePolicy(policy *experiment.AdaptivePolicy, buckets map[string]*bucket) {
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

func orderOnlineRows(rows []Row, scenario string) []onlineEntry {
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

func phaseRank(item Row) int {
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

func phaseLabel(item Row) string {
	return onlinePhases[phaseRank(item)]
}

func chooseOnlineCode(policy *experiment.AdaptivePolicy, item Row, key string) byte {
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
