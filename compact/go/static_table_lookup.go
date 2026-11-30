package compact

// 冻结静态表的运行时入口。表本身由 `cmd/table-freeze` 生成，
// 桶键只用发送端算得出来的字段：payload 类别、特征档和长度档。

const (
	staticColumnOneGbps   = 0
	staticColumn100Mbps   = 1
	staticColumn20Mbps    = 2
	staticGbpsOne         = 0.3162 // sqrt(1 * 0.1)
	staticGbpsHundredMbps = 0.0447 // sqrt(0.1 * 0.02)
)

// staticSizeBand 把任意窗口长度映射到三个测过的长度之一。
// 4–8 KiB 用 4 KiB 行，8–32 KiB 用 32 KiB 行，32–64 KiB 用 64 KiB 行。
func staticSizeBand(rawLen int) int {
	switch {
	case rawLen <= 8192:
		return 4096
	case rawLen <= 32768:
		return 32768
	default:
		return 65536
	}
}

// staticColumn 用 B_hat（Gbps）选三列之一；非正数表示链路未知，返回 -1 用兜底码。
func staticColumn(gbps float64) int {
	switch {
	case gbps <= 0:
		return -1
	case gbps >= staticGbpsOne:
		return staticColumnOneGbps
	case gbps >= staticGbpsHundredMbps:
		return staticColumn100Mbps
	default:
		return staticColumn20Mbps
	}
}

// StaticCode 查 Go 侧的冻结表。未知桶返回 raw。
func StaticCode(payload PayloadClass, feature FeatureClass, rawLen int, gbps float64) byte {
	return lookupStatic(staticTableGo, payload, feature, rawLen, gbps)
}

// StaticCodeRust 查 Rust 侧的冻结表，用于跨侧复算。
func StaticCodeRust(payload PayloadClass, feature FeatureClass, rawLen int, gbps float64) byte {
	return lookupStatic(staticTableRust, payload, feature, rawLen, gbps)
}

func lookupStatic(table []staticTableEntry, payload PayloadClass, feature FeatureClass, rawLen int, gbps float64) byte {
	size := staticSizeBand(rawLen)
	column := staticColumn(gbps)
	for _, entry := range table {
		if entry.payload != payload || entry.feature != feature || entry.size != size {
			continue
		}
		if column < 0 {
			return entry.fallback
		}
		return entry.code[column]
	}
	return CodecRaw
}
