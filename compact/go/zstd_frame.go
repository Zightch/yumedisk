package compact

import "encoding/binary"

// zstdFrameLen 返回第一个 zstd 帧的字节数。
//
// Go 的 DecodeAll 会接受拼接帧和尾部多余字节；wire format 只允许一个完整帧，
// 所以解码前先用这个函数定位帧边界。
func zstdFrameLen(src []byte) (int, bool) {
	if len(src) < 5 {
		return 0, false
	}
	if binary.LittleEndian.Uint32(src[0:4]) != 0xFD2FB528 {
		return 0, false
	}

	position := 4
	descriptor := src[position]
	position++
	if descriptor&0x08 != 0 {
		return 0, false
	}
	contentSizeFlag := (descriptor >> 6) & 3
	singleSegment := (descriptor>>5)&1 == 1
	hasChecksum := (descriptor>>2)&1 == 1
	dictionaryFlag := descriptor & 3

	if !singleSegment {
		position++
	}
	switch dictionaryFlag {
	case 0:
	case 1:
		position++
	case 2:
		position += 2
	case 3:
		position += 4
	}
	switch contentSizeFlag {
	case 0:
		if singleSegment {
			position++
		}
	case 1:
		position += 2
	case 2:
		position += 4
	case 3:
		position += 8
	}

	for {
		if position < 0 || position+3 > len(src) {
			return 0, false
		}
		header := uint32(src[position]) |
			uint32(src[position+1])<<8 |
			uint32(src[position+2])<<16
		position += 3

		lastBlock := header&1 == 1
		blockType := (header >> 1) & 3
		blockSize := int((header >> 3) & 0x1FFFFF)
		switch blockType {
		case 0, 2:
			position += blockSize
		case 1:
			position++
		default:
			return 0, false
		}
		if position > len(src) {
			return 0, false
		}
		if lastBlock {
			break
		}
	}

	if hasChecksum {
		position += 4
	}
	if position > len(src) {
		return 0, false
	}
	return position, true
}
