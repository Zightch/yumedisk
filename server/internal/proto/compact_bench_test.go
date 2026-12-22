package proto

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"math/rand/v2"
	"testing"
)

func BenchmarkCompactPayload(b *testing.B) {
	for _, size := range []int{4096, 65536} {
		random, table := make([]byte, size), make([]byte, size)
		rng := rand.New(rand.NewPCG(1, 2))
		for i := 0; i < size; i += 4 {
			binary.LittleEndian.PutUint32(random[i:], rng.Uint32())
			binary.LittleEndian.PutUint32(table[i:], uint32(i))
		}
		for _, sample := range []struct {
			name string
			data []byte
		}{
			{"zero", make([]byte, size)}, {"solid", bytes.Repeat([]byte{42}, size)},
			{"random", random}, {"text", bytes.Repeat([]byte("disk I/O"), size/8)}, {"table", table},
		} {
			for _, v := range DefaultCompactVersions() {
				b.Run(fmt.Sprintf("%s/%d/v%d", sample.name, size, v), func(b *testing.B) {
					cfg := DefaultDataPlaneConfig()
					codec, payload, err := encodeDataPlanePayloadForVersion(sample.data, v, cfg, 1)
					if err != nil {
						b.Fatal(err)
					}
					decoded, err := decodeDataPlanePayloadForVersion(codec, payload, uint32(size), v)
					if err != nil || !bytes.Equal(sample.data, decoded) {
						b.Fatal("roundtrip", err)
					}
					b.ReportAllocs()
					for b.Loop() {
						if _, _, err := encodeDataPlanePayloadForVersion(sample.data, v, cfg, 1); err != nil {
							b.Fatal(err)
						}
					}
					b.ReportMetric(float64(len(payload)), "wire-B")
				})
			}
		}
	}
}
