package compact

import "testing"

func TestStaticCodeSelectsColumnByBandwidth(t *testing.T) {
	entry := staticTableGo[0]
	if entry.size != 32768 {
		t.Fatalf("fixture entry changed: %+v", entry)
	}
	payload, feature := entry.payload, entry.feature

	if got := StaticCode(payload, feature, entry.size, 1); got != entry.code[staticColumnOneGbps] {
		t.Fatalf("1 Gbps code = %d, want %d", got, entry.code[staticColumnOneGbps])
	}
	if got := StaticCode(payload, feature, entry.size, 0.1); got != entry.code[staticColumn100Mbps] {
		t.Fatalf("100 Mbps code = %d, want %d", got, entry.code[staticColumn100Mbps])
	}
	if got := StaticCode(payload, feature, entry.size, 0.02); got != entry.code[staticColumn20Mbps] {
		t.Fatalf("20 Mbps code = %d, want %d", got, entry.code[staticColumn20Mbps])
	}
	if got := StaticCode(payload, feature, entry.size, 0); got != entry.fallback {
		t.Fatalf("unknown bandwidth code = %d, want fallback %d", got, entry.fallback)
	}
}

func TestStaticCodeMapsSizeBands(t *testing.T) {
	entry := staticTableGo[0]
	payload, feature := entry.payload, entry.feature
	for _, rawLen := range []int{4097, 8192, 20000, 32768} {
		if got := StaticCode(payload, feature, rawLen, 1); got != entry.code[staticColumnOneGbps] {
			t.Fatalf("rawLen %d code = %d, want %d", rawLen, got, entry.code[staticColumnOneGbps])
		}
	}
	if got := StaticCode(payload, feature, 40000, 1); got != CodecRaw {
		t.Fatalf("unmapped 64 KiB bucket should fall back to raw, got %d", got)
	}
}

func TestStaticCodeUsesBandwidthColumn(t *testing.T) {
	// 冻结表里 structured|audio-high|4096：1 Gbps 列是 raw，兜底列是 zstd-1。
	if got := StaticCode(ClassStructured, FeatureAudioHigh, 4096, 1); got != CodecRaw {
		t.Fatalf("1 Gbps code = %d, want raw", got)
	}
	if got := StaticCode(ClassStructured, FeatureAudioHigh, 4096, 0); got != CodecZstd1 {
		t.Fatalf("unknown-bandwidth code = %d, want zstd-1", got)
	}
}

func TestStaticCodeUnknownBucketIsRaw(t *testing.T) {
	if got := StaticCode(ClassEmpty, FeatureDenseCold, 65536, 1); got != CodecRaw {
		t.Fatalf("unknown bucket code = %d", got)
	}
}

func TestStaticColumnThresholds(t *testing.T) {
	cases := []struct {
		gbps float64
		want int
	}{
		{1, staticColumnOneGbps},
		{0.3162, staticColumnOneGbps},
		{0.3161, staticColumn100Mbps},
		{0.1, staticColumn100Mbps},
		{0.0447, staticColumn100Mbps},
		{0.0446, staticColumn20Mbps},
		{0.02, staticColumn20Mbps},
		{0, -1},
		{-1, -1},
	}
	for _, item := range cases {
		if got := staticColumn(item.gbps); got != item.want {
			t.Fatalf("staticColumn(%v) = %d, want %d", item.gbps, got, item.want)
		}
	}
}

func TestFrozenTablesAreBalanced(t *testing.T) {
	if len(staticTableGo) == 0 || len(staticTableRust) == 0 {
		t.Fatal("empty frozen table")
	}
	if len(staticTableGo) > 64 || len(staticTableRust) > 64 {
		t.Fatalf("too many buckets: go=%d rust=%d", len(staticTableGo), len(staticTableRust))
	}
	for _, table := range [][]staticTableEntry{staticTableGo, staticTableRust} {
		for _, entry := range table {
			switch entry.fallback {
			case CodecRaw, CodecZstd1, CodecZstd3, CodecZstdHigh, CodecSolidByte:
			default:
				t.Fatalf("invalid fallback code %d in %+v", entry.fallback, entry)
			}
		}
	}
}
