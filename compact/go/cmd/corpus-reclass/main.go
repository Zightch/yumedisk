// corpus-reclass 按当前分类规则重写 TSV 的 payload_class 列。
// 分类规则变化但测量不想重跑时使用；窗口内容和编码长度不变。
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"yumedisk/compact"
)

type sliceMeta struct {
	ID   string `json:"id"`
	File string `json:"file"`
}

func main() {
	dir := flag.String("dir", "", "manifest.jsonl 所在目录")
	tsvPath := flag.String("tsv", "", "要改写的 TSV")
	flag.Parse()
	if *dir == "" || *tsvPath == "" {
		fmt.Fprintln(os.Stderr, "usage: corpus-reclass -dir slices -tsv go.tsv")
		os.Exit(2)
	}

	classes := map[string]string{}
	manifest, err := os.Open(filepath.Join(*dir, "manifest.jsonl"))
	if err != nil {
		panic(err)
	}
	scanner := bufio.NewScanner(manifest)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for scanner.Scan() {
		var meta sliceMeta
		if err := json.Unmarshal(scanner.Bytes(), &meta); err != nil {
			panic(err)
		}
		raw, err := os.ReadFile(filepath.Join(*dir, filepath.FromSlash(meta.File)))
		if err != nil {
			panic(err)
		}
		classes[meta.ID] = string(compact.Classify(raw))
	}
	manifest.Close()

	input, err := os.Open(*tsvPath)
	if err != nil {
		panic(err)
	}
	defer input.Close()
	var out strings.Builder
	scanner = bufio.NewScanner(input)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	changed := 0
	for scanner.Scan() {
		line := scanner.Text()
		fields := strings.Split(line, "\t")
		if len(fields) < 7 || fields[0] == "impl" {
			out.WriteString(line)
			out.WriteByte('\n')
			continue
		}
		if class, ok := classes[fields[5]]; ok && class != fields[6] {
			fields[6] = class
			changed++
		}
		out.WriteString(strings.Join(fields, "\t"))
		out.WriteByte('\n')
	}
	if err := scanner.Err(); err != nil {
		panic(err)
	}
	if err := os.WriteFile(*tsvPath, []byte(out.String()), 0o644); err != nil {
		panic(err)
	}
	fmt.Printf("patched %s: %d rows changed\n", *tsvPath, changed)
}
