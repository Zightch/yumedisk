package transport

import (
	"context"
	"crypto/tls"
	"log"
	"net"
	"os"
	"time"

	"yumedisk/server/internal/proto"
)

// capacitySampleInterval 是已交付字节的采样间隔。100 ms 一拍，proto 的
// 滑动窗口取 200 拍（20 秒）的最大值。
const capacitySampleInterval = 100 * time.Millisecond

var capacityLogEnabled = os.Getenv("YUMEDISK_CAPACITY_LOG") != ""

// startCapacitySampler 定期读连接的已交付/已发送字节数，算出差分速率并喂给
// proto 的窗口估计。非 TCP 连接、TLS 取不到下层连接、或平台不支持时直接返回。
func startCapacitySampler(ctx context.Context, conn net.Conn) {
	tcp := unwrapTCPConn(conn)
	if tcp == nil {
		return
	}
	go func() {
		ticker := time.NewTicker(capacitySampleInterval)
		defer ticker.Stop()
		var lastBytes uint64
		var lastAt time.Time
		haveBaseline := false
		ticks := 0
		for {
			select {
			case <-ctx.Done():
				return
			case now := <-ticker.C:
				ticks++
				bytes, ok := deliveredBytesFromTCP(tcp)
				rate := 0.0
				if !ok {
					// 这一拍拿不到计数：喂 0 让窗口老化，并重建基线。
					haveBaseline = false
				} else {
					if haveBaseline && now.After(lastAt) && bytes > lastBytes {
						elapsed := now.Sub(lastAt)
						rate = float64(bytes-lastBytes) * 8 / float64(elapsed.Nanoseconds())
					}
					lastBytes, lastAt, haveBaseline = bytes, now, true
				}
				proto.ObserveDeliveredGbps(rate)
				if capacityLogEnabled && ticks%8 == 0 {
					log.Printf(
						"delivered sample=%.3f window=%.3f busy=%.3f selection=%.3f",
						rate,
						proto.DeliveredGbps(),
						proto.EstimatedGbps(),
						proto.SelectionGbps(),
					)
				}
			}
		}
	}()
}

func unwrapTCPConn(conn net.Conn) *net.TCPConn {
	for conn != nil {
		switch typed := conn.(type) {
		case *net.TCPConn:
			return typed
		case *tls.Conn:
			conn = typed.NetConn()
		default:
			return nil
		}
	}
	return nil
}
