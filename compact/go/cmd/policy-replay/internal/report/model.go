package report

const (
	codeRaw = iota
	codeZ1
	codeZ2
	codeZ3
	codeFlate4
	codeFlate8
	codeSolid
)

var bandwidths = []float64{1, 0.1, 0.02}
var bandwidthLabels = []string{"1Gbps", "100Mbps", "20Mbps"}

type Row struct {
	side    string
	fs      string
	region  string
	content string
	payload string
	feature string
	id      string
	size    int
	z1      int
	z2      int
	z3      int
	flate4  int
	flate8  int
	z1ns    int64
	z2ns    int64
	z3ns    int64
}

func (r Row) Side() string {
	return r.side
}

type cand struct {
	name string
	id   int
}

var tCands = []cand{
	{"raw", codeRaw},
	{"zstd-1", codeZ1},
	{"zstd-3", codeZ2},
	{"zstd-high", codeZ3},
	{"solid-byte", codeSolid},
}

var wireCands = []cand{
	{"raw", codeRaw},
	{"zstd-1", codeZ1},
	{"zstd-3", codeZ2},
	{"zstd-high", codeZ3},
	{"flate-4k", codeFlate4},
	{"flate-8k", codeFlate8},
	{"solid-byte", codeSolid},
}

type bucket struct {
	key      string
	rows     []Row
	complete []Row
	chosenT  int
	chosenW  int
	bestAt   [3]int
	tMissing bool
}

type evalResult struct {
	t        float64
	wire     int
	encode   int
	fallback int
}
