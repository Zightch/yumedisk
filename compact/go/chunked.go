package compact

import "encoding/binary"

func (e *Encoder) decodeChunked(body []byte, expectedLen int) ([]byte, error) {
	if len(body) < ChunkedFlateHeaderSize {
		return nil, newError(KindTruncatedBody, "body needs %d bytes, got %d", ChunkedFlateHeaderSize, len(body))
	}
	if body[0] != ChunkedFlateVersion {
		return nil, newError(KindUnsupportedChunkedVersion, "unsupported chunked-flate version %d", body[0])
	}
	chunkSize := int(binary.LittleEndian.Uint16(body[1:3]))
	if !ValidChunkSize(chunkSize) {
		return nil, newError(KindInvalidChunkSize, "invalid chunk size %d", chunkSize)
	}
	declared := int(binary.LittleEndian.Uint16(body[3:5]))
	expected := divCeil(expectedLen, chunkSize)
	if declared != expected {
		return nil, newError(KindInvalidChunkCount, "chunk count is %d, expected %d", declared, expected)
	}

	output := make([]byte, 0, expectedLen)
	position := ChunkedFlateHeaderSize
	remaining := expectedLen

	for index := 0; index < declared; index++ {
		chunkLen := chunkSize
		if remaining < chunkLen {
			chunkLen = remaining
		}
		if position+ChunkedChunkHeaderSize > len(body) {
			return nil, newError(KindTruncatedBody, "body needs %d bytes, got %d", position+ChunkedChunkHeaderSize, len(body))
		}
		payloadLen := int(binary.LittleEndian.Uint16(body[position : position+2]))
		flags := body[position+2]
		position += ChunkedChunkHeaderSize
		if flags&^byte(ChunkFlagStored) != 0 {
			return nil, newError(KindInvalidChunkFlags, "invalid chunk flags 0x%02x", flags)
		}
		if position+payloadLen > len(body) {
			return nil, newError(KindTruncatedBody, "body needs %d bytes, got %d", position+payloadLen, len(body))
		}
		payload := body[position : position+payloadLen]
		position += payloadLen

		if flags&ChunkFlagStored != 0 {
			if payloadLen != chunkLen {
				return nil, newError(KindLengthMismatch, "decoded length is %d, expected %d", payloadLen, chunkLen)
			}
			output = append(output, payload...)
		} else {
			if payloadLen > chunkLen {
				return nil, newError(KindBodyTooLarge, "chunk payload is %d bytes, limit is %d", payloadLen, chunkLen)
			}
			decoded, err := e.decompressChunk(payload, chunkLen)
			if err != nil {
				return nil, err
			}
			output = append(output, decoded...)
		}
		remaining -= chunkLen
	}

	if position != len(body) {
		return nil, newError(KindTrailingBytes, "compressed stream has %d trailing bytes", len(body)-position)
	}
	if len(output) != expectedLen {
		return nil, newError(KindLengthMismatch, "decoded length is %d, expected %d", len(output), expectedLen)
	}
	return output, nil
}
