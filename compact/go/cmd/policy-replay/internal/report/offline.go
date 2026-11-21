package report

import (
	"fmt"
	"sort"
	"strconv"
	"strings"
)

func BuildOffline(sides []string, rowsBySide map[string][]Row, decodeNS int64, holdout float64) string {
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
		complete := make([]Row, 0, len(validate))
		for _, item := range validate {
			if isComplete(item) {
				complete = append(complete, item)
			}
		}
		chooseStatic := func(item Row) int {
			b, ok := buckets[item.bucket()]
			if !ok || b.tMissing {
				return codeRaw
			}
			return b.chosenT
		}
		chooseWire := func(item Row) int {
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
			chooseBestAt := func(item Row) int {
				if id, ok := bestAt[item.bucket()]; ok {
					return id
				}
				return codeRaw
			}
			for _, policy := range []struct {
				name   string
				choose func(Row) int
			}{
				{"raw", func(Row) int { return codeRaw }},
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
		wireRaw := evalWire(validate, func(Row) int { return codeRaw })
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
