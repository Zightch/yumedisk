// policy-replay 读 corpus-measure 写出的 19 列 TSV，算静态成本表和策略后悔。
//
// 这个工具只回答两个问题：
//   - 每个桶按最小最大后悔值选一个码，和 oracle、by-len 差多少；
//   - 每个桶每个码的盈亏平衡带宽 B* 是多少。
//
// 它不编码，也不改 wire；同一份 TSV 两次运行给出同一份表。
package main

import (
	"flag"
	"fmt"
	"os"
	"sort"
	"strings"

	"yumedisk/compact/cmd/policy-replay/internal/report"
)

func main() {
	var tsvPaths string
	var outPath string
	var decodeNS int64
	var holdout float64
	var online bool
	var scenario string
	var b1 float64
	var b2 float64
	var tracePath string
	flag.StringVar(&tsvPaths, "tsv", "", "逗号分开的 corpus-measure TSV")
	flag.StringVar(&outPath, "out", "", "报告 TSV 路径；空则写 stdout")
	flag.Int64Var(&decodeNS, "decode-ns", 0, "每字节解码耗时（ns），默认 0 并标注")
	flag.Float64Var(&holdout, "holdout", 0.5, "按 id 稳定切分的验证集比例；0 表示全量回放")
	flag.BoolVar(&online, "online", false, "追加在线策略模拟")
	flag.StringVar(&scenario, "scenario", "bstep", "在线场景：bstep 或 phase")
	flag.Float64Var(&b1, "b1", 1, "在线场景的第一段带宽（Gbps）")
	flag.Float64Var(&b2, "b2", 0.02, "在线场景的第二段带宽（Gbps）")
	flag.StringVar(&tracePath, "trace", "", "真实 (phase, op, offset, length) trace；给了就按 trace 顺序回放")
	flag.Parse()
	if tsvPaths == "" {
		fmt.Fprintln(os.Stderr, "usage: policy-replay -tsv a.tsv,b.tsv [-out report.tsv]")
		os.Exit(2)
	}

	rowsBySide := map[string][]report.Row{}
	for _, path := range strings.Split(tsvPaths, ",") {
		path = strings.TrimSpace(path)
		if path == "" {
			continue
		}
		rows, err := report.ReadTSV(path)
		if err != nil {
			fmt.Fprintf(os.Stderr, "policy-replay: %v\n", err)
			os.Exit(1)
		}
		for _, item := range rows {
			rowsBySide[item.Side()] = append(rowsBySide[item.Side()], item)
		}
	}
	if len(rowsBySide) == 0 {
		fmt.Fprintln(os.Stderr, "policy-replay: no rows")
		os.Exit(1)
	}

	sides := make([]string, 0, len(rowsBySide))
	for side := range rowsBySide {
		sides = append(sides, side)
	}
	sort.Strings(sides)

	output := report.BuildOffline(sides, rowsBySide, decodeNS, holdout)
	if tracePath != "" {
		traceReport, err := report.BuildTrace(sides, rowsBySide, decodeNS, holdout, tracePath, b1, b2)
		if err != nil {
			fmt.Fprintln(os.Stderr, "policy-replay:", err)
			os.Exit(1)
		}
		output += traceReport
	} else if online {
		output += report.BuildOnline(sides, rowsBySide, decodeNS, holdout, scenario, b1, b2)
	}
	if outPath == "" {
		fmt.Print(output)
		return
	}
	if err := os.WriteFile(outPath, []byte(output), 0o644); err != nil {
		fmt.Fprintf(os.Stderr, "policy-replay: %v\n", err)
		os.Exit(1)
	}
}
