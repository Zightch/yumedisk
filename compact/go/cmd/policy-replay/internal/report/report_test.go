package report

import (
	"os"
	"path/filepath"
	"testing"
)

func TestMinSavings(t *testing.T) {
	cases := []struct{ size, want int }{
		{100, 64},
		{4096, 205},
		{32768, 1639},
		{61440, 3072},
	}
	for _, item := range cases {
		if got := minSavings(item.size); got != item.want {
			t.Errorf("minSavings(%d) = %d, want %d", item.size, got, item.want)
		}
	}
}

func TestEffectiveBody(t *testing.T) {
	item := Row{size: 4096, z1: 2000, z2: 4000, z3: 0}
	if got := effectiveBody(item, codeZ1); got != 2000 {
		t.Errorf("passing body = %d, want 2000", got)
	}
	if got := effectiveBody(item, codeZ2); got != 4096 {
		t.Errorf("failing body = %d, want raw 4096", got)
	}
	if got := effectiveBody(item, codeZ3); got != 4096 {
		t.Errorf("zero body = %d, want raw 4096", got)
	}
	solid := Row{size: 4096, payload: "solid-byte"}
	if got := effectiveBody(solid, codeSolid); got != 1 {
		t.Errorf("solid body = %d, want 1", got)
	}
}

func TestByLenCode(t *testing.T) {
	cases := []struct {
		item Row
		want int
	}{
		{Row{size: 512}, codeRaw},
		{Row{size: 2048}, codeZ1},
		{Row{size: 4096}, codeZ2},
		{Row{size: 32768}, codeZ2},
		{Row{size: 4096, payload: "solid-byte"}, codeSolid},
	}
	for _, item := range cases {
		if got := byLenCode(item.item); got != item.want {
			t.Errorf("byLenCode(%d, %s) = %d, want %d", item.item.size, item.item.payload, got, item.want)
		}
	}
}

func TestBestCandidateAtPicksTheCheaperCodePerBandwidth(t *testing.T) {
	item := Row{
		size: 4096,
		z1:   3800,
		z2:   1000,
		z3:   1000,
		z1ns: 1_000,
		z2ns: 500_000,
		z3ns: 500_000,
	}
	b := &bucket{complete: []Row{item}}
	if got := bestCandidateAt(b, 0, 1); got != codeZ1 {
		t.Errorf("1 Gbps code = %d, want zstd-1 %d", got, codeZ1)
	}
	if got := bestCandidateAt(b, 0, 0.02); got != codeZ2 {
		t.Errorf("20 Mbps code = %d, want zstd-3 %d", got, codeZ2)
	}
}

func TestSplitRowsIsStable(t *testing.T) {
	rows := []Row{
		{fs: "fat32", region: "file", id: "a"},
		{fs: "fat32", region: "file", id: "b"},
		{fs: "fat32", region: "meta", id: "c"},
		{fs: "exfat", region: "file", id: "d"},
	}
	train, validate := splitRows(rows, 0.5)
	if len(train)+len(validate) != len(rows) {
		t.Fatalf("split dropped rows: %d + %d != %d", len(train), len(validate), len(rows))
	}
	train2, validate2 := splitRows(rows, 0.5)
	if len(train2) != len(train) || len(validate2) != len(validate) {
		t.Fatal("split is not stable")
	}
	for index := range train {
		if train[index].id != train2[index].id {
			t.Fatalf("train Row %d changed: %s != %s", index, train[index].id, train2[index].id)
		}
	}
	for index := range validate {
		if validate[index].id != validate2[index].id {
			t.Fatalf("validate Row %d changed: %s != %s", index, validate[index].id, validate2[index].id)
		}
	}
}

func TestParseRow(t *testing.T) {
	fields := []string{
		"rust", "fat32", "fat-span", "meta", "4096", "id-1", "structured",
		"zstd-3", "1000", "zstd-3", "1000", "2000", "1900", "1800", "2100", "2050",
		"14800", "16500", "35000", "repeat",
	}
	item, err := parseRow(fields)
	if err != nil {
		t.Fatal(err)
	}
	if item.side != "rust" || item.content != "meta" || item.payload != "structured" ||
		item.feature != "repeat" || item.size != 4096 || item.z1 != 2000 || item.z3ns != 35000 {
		t.Fatalf("unexpected Row: %+v", item)
	}
}

func TestReadTrace(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "trace.tsv")
	content := "meta\tread\t0\t4096\njpg\tread\t16384\t61440\n"
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	entries, err := readTrace(path)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 2 || entries[0].phase != "meta" || entries[0].length != 4096 ||
		entries[1].phase != "jpg" || entries[1].length != 61440 {
		t.Fatalf("unexpected entries: %+v", entries)
	}
}
