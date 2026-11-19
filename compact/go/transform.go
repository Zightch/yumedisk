package compact

import "fmt"

// 变换只改变字节排列，不改压缩码和 wire format。版本 2/3 的静态表策略
// 会在特征档为 table-* 或 audio-* 时先试对应变换。

// DeltaU32 对 little-endian u32 序列做一阶差分：第一个字原样保留，
// 之后每个字减去前一个字（按 32 位回绕）。长度必须是 4 的倍数。
func DeltaU32(input []byte) ([]byte, error) {
	if len(input)%4 != 0 {
		return nil, fmt.Errorf("delta-u32 needs a multiple of 4 bytes, got %d", len(input))
	}
	output := make([]byte, len(input))
	previous := uint32(0)
	for index := 0; index < len(input); index += 4 {
		word := uint32(input[index]) |
			uint32(input[index+1])<<8 |
			uint32(input[index+2])<<16 |
			uint32(input[index+3])<<24
		delta := word - previous
		if index == 0 {
			delta = word
		}
		output[index] = byte(delta)
		output[index+1] = byte(delta >> 8)
		output[index+2] = byte(delta >> 16)
		output[index+3] = byte(delta >> 24)
		previous = word
	}
	return output, nil
}

// UndeltaU32 还原 DeltaU32。
func UndeltaU32(input []byte) ([]byte, error) {
	if len(input)%4 != 0 {
		return nil, fmt.Errorf("delta-u32 needs a multiple of 4 bytes, got %d", len(input))
	}
	output := make([]byte, len(input))
	previous := uint32(0)
	for index := 0; index < len(input); index += 4 {
		delta := uint32(input[index]) |
			uint32(input[index+1])<<8 |
			uint32(input[index+2])<<16 |
			uint32(input[index+3])<<24
		word := delta
		if index != 0 {
			word = delta + previous
		}
		output[index] = byte(word)
		output[index+1] = byte(word >> 8)
		output[index+2] = byte(word >> 16)
		output[index+3] = byte(word >> 24)
		previous = word
	}
	return output, nil
}

// DeltaU16 对 little-endian u16 序列做一阶差分。长度必须是 2 的倍数。
func DeltaU16(input []byte) ([]byte, error) {
	if len(input)%2 != 0 {
		return nil, fmt.Errorf("delta-u16 needs an even length, got %d", len(input))
	}
	output := make([]byte, len(input))
	previous := uint16(0)
	for index := 0; index < len(input); index += 2 {
		word := uint16(input[index]) | uint16(input[index+1])<<8
		delta := word - previous
		if index == 0 {
			delta = word
		}
		output[index] = byte(delta)
		output[index+1] = byte(delta >> 8)
		previous = word
	}
	return output, nil
}

// UndeltaU16 还原 DeltaU16。
func UndeltaU16(input []byte) ([]byte, error) {
	if len(input)%2 != 0 {
		return nil, fmt.Errorf("delta-u16 needs an even length, got %d", len(input))
	}
	output := make([]byte, len(input))
	previous := uint16(0)
	for index := 0; index < len(input); index += 2 {
		delta := uint16(input[index]) | uint16(input[index+1])<<8
		word := delta
		if index != 0 {
			word = delta + previous
		}
		output[index] = byte(word)
		output[index+1] = byte(word >> 8)
		previous = word
	}
	return output, nil
}

// Shuffle16 把 16 位样本按字节平面拆开：所有低字节在前，所有高字节在后。
// 长度必须是 2 的倍数。
func Shuffle16(input []byte) ([]byte, error) {
	if len(input)%2 != 0 {
		return nil, fmt.Errorf("shuffle16 needs an even length, got %d", len(input))
	}
	half := len(input) / 2
	output := make([]byte, len(input))
	for index := 0; index < half; index++ {
		output[index] = input[index*2]
		output[half+index] = input[index*2+1]
	}
	return output, nil
}

// Unshuffle16 还原 Shuffle16。
func Unshuffle16(input []byte) ([]byte, error) {
	if len(input)%2 != 0 {
		return nil, fmt.Errorf("shuffle16 needs an even length, got %d", len(input))
	}
	half := len(input) / 2
	output := make([]byte, len(input))
	for index := 0; index < half; index++ {
		output[index*2] = input[index]
		output[index*2+1] = input[half+index]
	}
	return output, nil
}
