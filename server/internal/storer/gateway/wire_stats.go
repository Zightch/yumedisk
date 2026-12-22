package gateway

import (
	"fmt"
	"os"
	"sync/atomic"
	"time"
)

var (
	wireReadPayload  atomic.Int64
	wireReadRaw      atomic.Int64
	wireWritePayload atomic.Int64
	wireWriteRaw     atomic.Int64
)

// 数据面字节统计，只在设置 YUMEDISK_WIRE_STATS 时写文件；用于端到端 A/B。
func StartWireStats(path string) (func(), error) {
	file, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return nil, err
	}
	done := make(chan struct{})
	flushed := make(chan struct{})
	write := func() {
		_, _ = fmt.Fprintln(file,
			wireReadPayload.Load(), wireReadRaw.Load(),
			wireWritePayload.Load(), wireWriteRaw.Load())
	}
	go func() {
		defer close(flushed)
		ticker := time.NewTicker(500 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-done:
				write()
				_ = file.Sync()
				_ = file.Close()
				return
			case <-ticker.C:
				write()
			}
		}
	}()
	return func() { close(done); <-flushed }, nil
}
