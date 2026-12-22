package experiment

import "yumedisk/compact"

import "encoding/binary"

// RegionBytes 是一个 LBA 区域的大小。区域号是载荷起始偏移除以这个值。
const RegionBytes = 1 << 20

// BackoffCap 是连续失败后最多跳过的试压缩次数。
const BackoffCap = 128

const (
	tableMinWords  = 32
	tableMaxDeltas = 256
	minProbeLen    = 1024
)

type regionState struct {
	skipLeft uint32
	nextSkip uint32
}

// RegionPolicy 记住一张盘上哪些 1 MiB 区域最近试压缩失败。
// 按盘各持有一个。给定同一段偏移、载荷和编码长度，选择结果是确定的。
type RegionPolicy struct {
	regions map[uint64]regionState
}

func NewRegionPolicy() *RegionPolicy {
	return &RegionPolicy{regions: make(map[uint64]regionState)}
}

// SkipLeft 返回这个偏移所在区域还要跳过几次试压缩。
func (p *RegionPolicy) SkipLeft(offset uint64) uint32 {
	state, ok := p.regions[offset/RegionBytes]
	if !ok {
		return 0
	}
	return state.skipLeft
}

// SelectWith 选择这次要发出的压缩码。
// encode 最多调用一次，参数是准备尝试的压缩码，返回值是 body 长度。
// 返回值等于尝试的压缩码时发送这次 body；等于 raw 时发送原始字节。
// 退避期间不会调用 encode。
func (p *RegionPolicy) SelectWith(offset uint64, input []byte, profile compact.Profile, encode func(code byte, input []byte) int) byte {
	if len(input) == 0 {
		return compact.CodecRaw
	}
	class := compact.Classify(input)
	region := offset / RegionBytes
	if class == compact.ClassSolidByte {
		delete(p.regions, region)
		return compact.CodecSolidByte
	}
	if len(input) < minProbeLen {
		return compact.CodecRaw
	}

	table := LooksLikeTable(input)
	if !table && p.consumeSkip(region) {
		return compact.CodecRaw
	}

	code := byte(compact.CodecRaw)
	if class == compact.ClassIncompressible {
		// 直方图会把机器码、字形、PCM 和平滑图像判成不可压。这里只试 zstd-1。
		code = compact.CodecZstd1
	} else {
		code = compact.Select(class, len(input), profile)
	}
	if code == compact.CodecRaw || code == compact.CodecSolidByte {
		return code
	}

	encodedLen := encode(code, input)
	if compact.MeetsSavingsFloor(len(input), encodedLen) {
		delete(p.regions, region)
		return code
	}
	if !table {
		p.noteFailure(region)
	}
	return compact.CodecRaw
}

func (p *RegionPolicy) consumeSkip(region uint64) bool {
	state, ok := p.regions[region]
	if !ok || state.skipLeft == 0 {
		return false
	}
	state.skipLeft--
	p.regions[region] = state
	return true
}

func (p *RegionPolicy) noteFailure(region uint64) {
	state, ok := p.regions[region]
	if !ok {
		state = regionState{nextSkip: 1}
	}
	skip := state.nextSkip
	state.skipLeft = skip
	next := skip * 2
	if next > BackoffCap {
		next = BackoffCap
	}
	state.nextSkip = next
	p.regions[region] = state
}

// LooksLikeTable 判断相邻 little-endian u32 的差分是否集中在同一个值。
// 密集 FAT 链几乎全是差分 1。快速编码器失败时不能据此退避整个区域。
func LooksLikeTable(input []byte) bool {
	words := len(input) / 4
	if words < tableMinWords {
		return false
	}
	deltasAvailable := words - 1
	stride := 1
	if deltasAvailable > tableMaxDeltas {
		stride = deltasAvailable / tableMaxDeltas
	}
	counts := make(map[uint32]uint32)
	taken := uint32(0)
	for index := 0; index < deltasAvailable && taken < tableMaxDeltas; index += stride {
		left := binary.LittleEndian.Uint32(input[index*4:])
		right := binary.LittleEndian.Uint32(input[(index+1)*4:])
		counts[right-left]++
		taken++
	}
	mode := uint32(0)
	for _, count := range counts {
		if count > mode {
			mode = count
		}
	}
	return mode*2 >= taken
}
