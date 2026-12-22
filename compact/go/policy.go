package compact

// Profile 是运行档位。档位只影响选择结果，不改变 wire format。
type Profile string

const (
	ProfileCPU      Profile = "cpu"
	ProfileBalanced Profile = "balanced"
	ProfileNetwork  Profile = "network"
)

// PayloadClass 是载荷的粗分类。
type PayloadClass string

const (
	ClassEmpty          PayloadClass = "empty"
	ClassSolidByte      PayloadClass = "solid-byte"
	ClassIncompressible PayloadClass = "incompressible"
	ClassSparse         PayloadClass = "sparse"
	ClassStructured     PayloadClass = "structured"
	ClassText           PayloadClass = "text"
)

const classifySampleLimit = 4096

// Classify 判断载荷类别。规则与 Rust 侧保持一致。
func Classify(input []byte) PayloadClass {
	if len(input) == 0 {
		return ClassEmpty
	}
	if IsSolidByte(input) {
		return ClassSolidByte
	}
	return classifyMixed(input, nil)
}

func classifyMixed(input []byte, features *Features) PayloadClass {
	step := divCeil(len(input), classifySampleLimit)
	var histogram [256]int
	zeros := 0
	printable := 0
	total := 0
	for index := 0; index < len(input); index += step {
		value := input[index]
		histogram[value]++
		total++
		if value == 0 {
			zeros++
		}
		if isPrintable(value) {
			printable++
		}
	}

	zeroRatio := float64(zeros) / float64(total)
	printableRatio := float64(printable) / float64(total)
	distinct := 0
	for _, count := range histogram {
		if count > 0 {
			distinct++
		}
	}

	switch {
	case zeroRatio >= 0.70:
		return ClassSparse
	case zeroRatio >= 0.20:
		return ClassStructured
	case distinct <= 64 && printableRatio >= 0.80:
		return ClassText
	case distinct >= 200 && zeroRatio < 0.05:
		// 高字节多样性不等于不可压：平滑的 PCM、字体和部分机器码也会落在
		// 这里。用 1 KiB 采样上的低阶特征把它们和 JPEG/已压缩数据分开。
		if features == nil {
			sample := Analyze(input)
			features = &sample
		}
		if features.DeltaEntropy < incompressibleDeltaEntropy ||
			features.ByteEntropy < incompressibleByteEntropy ||
			features.RepeatRate >= incompressibleRepeatRate ||
			features.TableScore >= incompressibleTableScore {
			return ClassStructured
		}
		return ClassIncompressible
	case printableRatio >= 0.80:
		return ClassText
	default:
		return ClassStructured
	}
}

// incompressible 分支的特征门槛。只用于把“字节分布均匀但仍有结构”的
// PCM、字体和机器码从 JPEG/已压缩数据里分出来。
const (
	incompressibleDeltaEntropy = 13.0
	incompressibleByteEntropy  = 7.0
	incompressibleRepeatRate   = 0.03
	incompressibleTableScore   = 0.30
)

func isPrintable(value byte) bool {
	return (value >= 0x21 && value <= 0x7E) ||
		value == ' ' || value == '\r' || value == '\n' || value == '\t'
}

// Select 根据载荷类别、长度和档位选择压缩码。
func Select(class PayloadClass, rawLen int, profile Profile) byte {
	switch class {
	case ClassEmpty:
		return CodecRaw
	case ClassSolidByte:
		return CodecSolidByte
	case ClassIncompressible:
		return CodecRaw
	}

	switch profile {
	case ProfileCPU:
		if rawLen < 1024 {
			return CodecRaw
		}
		return CodecZstd1
	case ProfileBalanced:
		switch {
		case rawLen < 1024:
			return CodecRaw
		case rawLen < 4096:
			return CodecZstd1
		case class == ClassSparse:
			return CodecZstdHigh
		default:
			return CodecZstd3
		}
	case ProfileNetwork:
		switch {
		case rawLen < 1024:
			return CodecRaw
		case rawLen < 4096:
			return CodecZstd1
		case class == ClassSparse:
			return CodecZstdHigh
		case class == ClassStructured && rawLen >= 32768:
			return CodecZstdHigh
		default:
			return CodecZstd3
		}
	default:
		return CodecRaw
	}
}

// SelectFor 先分类再选择。
func SelectFor(input []byte, profile Profile) byte {
	return Select(Classify(input), len(input), profile)
}
