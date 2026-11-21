package report

import (
	"math"
	"sort"
	"strconv"
)

func buildBuckets(rows []Row, decodeNS int64) map[string]*bucket {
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

func isComplete(item Row) bool {
	return item.z1ns > 0 && item.z2ns > 0 && item.z3ns > 0 && item.size > 0
}

func (r Row) bucket() string {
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

func bodyOf(r Row, id int) int {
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

func encOf(r Row, id int) int64 {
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

func hasTiming(r Row, id int) bool {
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

func isValid(r Row, id int) bool {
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

func effectiveBody(r Row, id int) int {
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

func costNS(r Row, id int, gbps float64, decodeNS int64) (float64, bool) {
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

func byLenCode(r Row) int {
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

func oracleCode(gbps float64, decodeNS int64) func(Row) int {
	return func(r Row) int {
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

func oracleWireCode(r Row) int {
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

func evalT(rows []Row, choose func(Row) int, gbps float64, decodeNS int64) evalResult {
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

func evalWire(rows []Row, choose func(Row) int) evalResult {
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
