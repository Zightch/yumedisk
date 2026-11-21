package report

import (
	"fmt"
	"math"
)

func ratio(value, base float64) string {
	if base == 0 {
		return "-"
	}
	return fmt.Sprintf("%.4f", value/base)
}

func ratioInt(value, base int) string {
	if base == 0 {
		return "-"
	}
	return fmt.Sprintf("%.4f", float64(value)/float64(base))
}

func percent(value float64, ok bool) string {
	if !ok {
		return "-"
	}
	return fmt.Sprintf("%.4f", value)
}

func nanos(value float64, ok bool) string {
	if !ok || math.IsNaN(value) {
		return "-"
	}
	return fmt.Sprintf("%.2f", value)
}

func bStar(saving, cpu float64, ok bool) string {
	if !ok || cpu <= 0 || saving <= 0 {
		return "-"
	}
	return fmt.Sprintf("%.3f", 8*saving/cpu)
}

func yesNo(value bool) string {
	if value {
		return "yes"
	}
	return "no"
}
