// abwork 是端到端 A/B 的小型随机 IO 负载工具，直接打原始卷。
// 用法（管理员）：abwork -volume \\.\D: -seconds 20 -read-pct 70
package main

import (
	"flag"
	"fmt"
	"math/rand"
	"os"
	"sort"
	"syscall"
	"time"
	"unsafe"
)

const fileFlagNoBuffering = 0x20000000

func main() {
	volume := flag.String("volume", `\\.\D:`, "原始卷路径")
	seconds := flag.Int("seconds", 20, "运行秒数")
	readPct := flag.Int("read-pct", 70, "读操作百分比")
	blockSize := flag.Int("block", 4096, "块大小")
	spanMB := flag.Int("span-mb", 128, "访问范围（MB）")
	flag.Parse()

	path, err := syscall.UTF16PtrFromString(*volume)
	if err != nil {
		panic(err)
	}
	handle, err := syscall.CreateFile(
		path,
		syscall.GENERIC_READ|syscall.GENERIC_WRITE,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE,
		nil,
		syscall.OPEN_EXISTING,
		fileFlagNoBuffering,
		0,
	)
	if err != nil {
		panic(err)
	}
	file := os.NewFile(uintptr(handle), *volume)
	defer file.Close()

	raw := make([]byte, *blockSize+4096)
	offset := int(uintptr(unsafe.Pointer(&raw[0])) & 4095)
	if offset != 0 {
		offset = 4096 - offset
	}
	buffer := raw[offset : offset+*blockSize]

	span := int64(*spanMB) << 20
	blocks := span / int64(*blockSize)
	random := rand.New(rand.NewSource(1))

	latencies := make([]time.Duration, 0, 1<<20)
	deadline := time.Now().Add(time.Duration(*seconds) * time.Second)
	var reads, writes int
	start := time.Now()
	for time.Now().Before(deadline) {
		block := random.Int63n(blocks)
		at := block * int64(*blockSize)
		begin := time.Now()
		if random.Intn(100) < *readPct {
			_, err = file.ReadAt(buffer, at)
			reads++
		} else {
			_, err = file.WriteAt(buffer, at)
			writes++
		}
		if err != nil {
			panic(err)
		}
		latencies = append(latencies, time.Since(begin))
	}
	elapsed := time.Since(start)

	sort.Slice(latencies, func(i, j int) bool { return latencies[i] < latencies[j] })
	percentile := func(p float64) time.Duration {
		if len(latencies) == 0 {
			return 0
		}
		index := int(float64(len(latencies)-1) * p)
		return latencies[index]
	}
	total := reads + writes
	fmt.Printf("ops=%d reads=%d writes=%d iops=%.1f p50_us=%.0f p99_us=%.0f max_us=%.0f\n",
		total, reads, writes, float64(total)/elapsed.Seconds(),
		float64(percentile(0.50).Nanoseconds())/1000,
		float64(percentile(0.99).Nanoseconds())/1000,
		float64(latencies[len(latencies)-1].Nanoseconds())/1000)
}
