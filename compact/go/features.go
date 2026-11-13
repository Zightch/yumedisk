package compact

import "math"

// 特征只从最多 1 KiB 的对齐采样上算，成本固定，不需要为每个块分配状态。
// Rust 侧 `policy/features.rs` 保持同样的采样和公式。
const (
	featureWordLimit  = 512 // 16 位采样上限，正好 1 KiB
	featureDWordLimit = 256 // 32 位采样上限
	featureSlotCount  = 128 // repeat_rate 的直接映射表槽数
)

// Features 是分类用的低成本特征。
type Features struct {
	// ByteEntropy 是采样字节的一阶熵，单位 bit/byte，范围 0..8。
	ByteEntropy float64
	// DeltaEntropy 是相邻 16 位字差值的熵，单位 bit，范围 0..16。
	// 平滑的 PCM 和递增表项低，JPEG/PNG/已压缩数据接近 16。
	DeltaEntropy float64
	// RepeatRate 是 32 位字在采样里重复出现的比例，范围 0..1。
	RepeatRate float64
	// TableScore 是相邻 32 位字差值落在 ±4096 内的比例，范围 0..1。
	TableScore float64
}

// FeatureClass 是桶里的“特征档”。分类决定压缩码，特征档只把成本差异大的
// 窗口分开记账；两者都只看窗口本身。
type FeatureClass string

const (
	FeatureTableHot   FeatureClass = "table-hot"
	FeatureTableCold  FeatureClass = "table-cold"
	FeatureAudioLow   FeatureClass = "audio-low"
	FeatureAudioHigh  FeatureClass = "audio-high"
	FeatureRepeatHigh FeatureClass = "repeat-high"
	FeatureRepeatLow  FeatureClass = "repeat-low"
	FeatureDenseVHot  FeatureClass = "dense-vhot"
	FeatureDenseHot   FeatureClass = "dense-hot"
	FeatureDenseCold  FeatureClass = "dense-cold"
)

// ClassifyFeature 按固定优先级给出特征档：表窗口、低差熵（PCM 类）、
// 高频重复，其余为 dense。
func ClassifyFeature(features Features) FeatureClass {
	switch {
	case features.TableScore >= incompressibleTableScore:
		if features.ByteEntropy >= 6.0 {
			return FeatureTableHot
		}
		return FeatureTableCold
	case features.DeltaEntropy < 9.0:
		return FeatureAudioLow
	case features.DeltaEntropy < incompressibleDeltaEntropy:
		return FeatureAudioHigh
	case features.RepeatRate >= 0.10:
		return FeatureRepeatHigh
	case features.RepeatRate >= incompressibleRepeatRate:
		return FeatureRepeatLow
	case features.ByteEntropy >= 7.7:
		return FeatureDenseVHot
	case features.ByteEntropy >= 7.4:
		return FeatureDenseHot
	default:
		return FeatureDenseCold
	}
}

// FeatureClassOf 是 Analyze 加 ClassifyFeature 的便捷入口。
func FeatureClassOf(input []byte) FeatureClass {
	return ClassifyFeature(Analyze(input))
}

// Analyze 计算载荷特征。16 位和 32 位各自按对齐步长采样，最多读 1 KiB /
// 1 KiB，保证不会因为跨度采样把字拆开。
func Analyze(input []byte) Features {
	var byteHistogram [256]int
	var deltaHigh [256]int
	var deltaLow [256]int

	words := len(input) / 2
	step := divCeil(words, featureWordLimit)
	if step < 1 {
		step = 1
	}
	count := divCeil(words, step)
	if count > featureWordLimit {
		count = featureWordLimit
	}

	prev := uint16(0)
	for index := 0; index < count; index++ {
		position := index * step * 2
		if position+1 >= len(input) {
			break
		}
		value := uint16(input[position]) | uint16(input[position+1])<<8
		byteHistogram[input[position]]++
		byteHistogram[input[position+1]]++
		delta := value - prev
		deltaHigh[byte(delta>>8)]++
		deltaLow[byte(delta)]++
		prev = value
	}

	dwords := len(input) / 4
	step4 := divCeil(dwords, featureDWordLimit)
	if step4 < 1 {
		step4 = 1
	}
	count4 := divCeil(dwords, step4)
	if count4 > featureDWordLimit {
		count4 = featureDWordLimit
	}

	var tags [featureSlotCount]uint32
	var used [featureSlotCount]bool
	prevWord := uint32(0)
	repeats := 0
	tableHits := 0
	seen := 0
	for index := 0; index < count4; index++ {
		position := index * step4 * 4
		if position+3 >= len(input) {
			break
		}
		word := uint32(input[position]) |
			uint32(input[position+1])<<8 |
			uint32(input[position+2])<<16 |
			uint32(input[position+3])<<24
		if seen > 0 {
			delta := int32(word - prevWord)
			if delta >= -4096 && delta <= 4096 {
				tableHits++
			}
		}
		slot := int((word*2654435761)>>24) & (featureSlotCount - 1)
		if used[slot] && tags[slot] == word {
			repeats++
		} else {
			used[slot] = true
			tags[slot] = word
		}
		prevWord = word
		seen++
	}

	return Features{
		ByteEntropy:  entropy(byteHistogram[:], count*2),
		DeltaEntropy: entropy(deltaHigh[:], count) + entropy(deltaLow[:], count),
		RepeatRate:   ratio(repeats, seen),
		TableScore:   ratio(tableHits, seen),
	}
}

func entropy(histogram []int, total int) float64 {
	if total <= 0 {
		return 0
	}
	sum := 0.0
	for _, count := range histogram {
		if count == 0 {
			continue
		}
		p := float64(count) / float64(total)
		sum -= p * math.Log2(p)
	}
	return sum
}

func ratio(part, total int) float64 {
	if total <= 0 {
		return 0
	}
	return float64(part) / float64(total)
}
