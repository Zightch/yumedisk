package compact

import (
	"math"
	"testing"
)

func TestAnalyzeSeparatesNoiseFromCorrelatedData(t *testing.T) {
	noise := xorshiftBytes(32*1024, 0x5eed5eed)
	noiseFeatures := Analyze(noise)
	if noiseFeatures.ByteEntropy < 7.5 {
		t.Fatalf("noise byte entropy = %.2f", noiseFeatures.ByteEntropy)
	}
	if noiseFeatures.DeltaEntropy < 14.5 {
		t.Fatalf("noise delta entropy = %.2f", noiseFeatures.DeltaEntropy)
	}
	if noiseFeatures.RepeatRate > 0.02 || noiseFeatures.TableScore > 0.02 {
		t.Fatalf("noise repeat = %.3f table = %.3f", noiseFeatures.RepeatRate, noiseFeatures.TableScore)
	}

	table := counterBytes(32 * 1024)
	tableFeatures := Analyze(table)
	if tableFeatures.DeltaEntropy > 6 {
		t.Fatalf("counter delta entropy = %.2f", tableFeatures.DeltaEntropy)
	}
	if tableFeatures.TableScore < 0.95 {
		t.Fatalf("counter table score = %.3f", tableFeatures.TableScore)
	}

	repeated := make([]byte, 32*1024)
	for index := 0; index+3 < len(repeated); index += 4 {
		value := uint32(0xdeadbeef)
		if index/4%3 == 0 {
			value = 0x12345678
		}
		repeated[index] = byte(value)
		repeated[index+1] = byte(value >> 8)
		repeated[index+2] = byte(value >> 16)
		repeated[index+3] = byte(value >> 24)
	}
	repeatedFeatures := Analyze(repeated)
	if repeatedFeatures.RepeatRate < 0.5 {
		t.Fatalf("repeated repeat rate = %.3f", repeatedFeatures.RepeatRate)
	}
}

func TestClassifyPCMIsNotIncompressible(t *testing.T) {
	pcm := pcmBytes(32 * 1024)
	class := Classify(pcm)
	if class == ClassIncompressible {
		t.Fatalf("correlated PCM classified as %s", class)
	}
	if class != ClassStructured {
		t.Fatalf("correlated PCM classified as %s", class)
	}
}

func TestClassifyNoiseStaysIncompressible(t *testing.T) {
	if class := Classify(xorshiftBytes(32*1024, 0xfeedfacecafebeef)); class != ClassIncompressible {
		t.Fatalf("noise classified as %s", class)
	}
}

// pcmBytes 生成一段围绕 0x2000 的 16 位随机游走，高字节始终非 0，
// 避免被 zeroRatio 规则提前分到 structured。
func pcmBytes(length int) []byte {
	output := make([]byte, 0, length)
	state := uint32(0x12345678)
	value := 8192
	for len(output)+1 < length {
		state = state*1103515245 + 12345
		step := int(state>>16)%1201 - 600
		value += step
		if value < 4096 {
			value = 4096
		}
		if value > 12000 {
			value = 12000
		}
		sample := uint16(value)
		output = append(output, byte(sample), byte(sample>>8))
	}
	return output
}

func TestClassifyFeatureSeparatesShapes(t *testing.T) {
	if class := FeatureClassOf(counterBytes(32 * 1024)); class != FeatureTableHot && class != FeatureTableCold {
		t.Fatalf("counter feature class = %s", class)
	}

	ramp := make([]byte, 32*1024)
	for index := 0; index+1 < len(ramp); index += 2 {
		value := uint16(index / 2)
		ramp[index] = byte(value)
		ramp[index+1] = byte(value >> 8)
	}
	if class := FeatureClassOf(ramp); class != FeatureAudioLow {
		t.Fatalf("ramp feature class = %s", class)
	}

	mixed := make([]byte, 1024)
	state := uint64(0x9e3779b9)
	for index := 0; index+3 < len(mixed); index += 4 {
		state ^= state << 13
		state ^= state >> 7
		state ^= state << 17
		value := uint32(state)
		if index/4%4 == 0 {
			value = 0x9e3779b9
		}
		mixed[index] = byte(value)
		mixed[index+1] = byte(value >> 8)
		mixed[index+2] = byte(value >> 16)
		mixed[index+3] = byte(value >> 24)
	}
	if class := FeatureClassOf(mixed); class != FeatureRepeatHigh {
		t.Fatalf("mixed feature class = %s", class)
	}

	if class := FeatureClassOf(xorshiftBytes(32*1024, 7)); class != FeatureDenseVHot {
		t.Fatalf("noise feature class = %s", class)
	}
}

func TestFeaturesAreBounded(t *testing.T) {
	for _, input := range [][]byte{nil, {}, {1}, {1, 2, 3}, xorshiftBytes(1024, 7), counterBytes(1024)} {
		features := Analyze(input)
		if features.ByteEntropy < 0 || features.ByteEntropy > 8.001 {
			t.Fatalf("byte entropy out of range: %+v", features)
		}
		if features.DeltaEntropy < 0 || features.DeltaEntropy > 16.001 {
			t.Fatalf("delta entropy out of range: %+v", features)
		}
		if features.RepeatRate < 0 || features.RepeatRate > 1 ||
			features.TableScore < 0 || features.TableScore > 1 {
			t.Fatalf("ratio out of range: %+v", features)
		}
		if math.IsNaN(features.ByteEntropy) || math.IsNaN(features.DeltaEntropy) {
			t.Fatalf("NaN feature: %+v", features)
		}
	}
}
