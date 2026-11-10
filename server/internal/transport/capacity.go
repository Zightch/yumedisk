package transport

import (
	"context"
	"crypto/tls"
	"log"
	"math"
	"net"
	"os"
	"time"

	"yumedisk/server/internal/proto"
)

// capacitySampleInterval 是 TCP 容量采样的间隔。cwnd/RTT 变化比 busy-time
// 慢，250 ms 足够；太密只会增加 syscall 开销。
const capacitySampleInterval = 250 * time.Millisecond

var capacityLogEnabled = os.Getenv("YUMEDISK_CAPACITY_LOG") != ""

// startCapacitySampler 定期从连接读取 cwnd/RTT 并喂给 proto 的容量估计。
// 非 TCP 连接、TLS 取不到下层连接、或平台不支持时直接返回，不影响运行时。
func startCapacitySampler(ctx context.Context, conn net.Conn) {
	tcp := unwrapTCPConn(conn)
	if tcp == nil {
		return
	}
	go func() {
		ticker := time.NewTicker(capacitySampleInterval)
		defer ticker.Stop()
		samples := 0
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				gbps, ok := capacityGbpsFromTCP(tcp)
				if !ok {
					continue
				}
				proto.ObserveCapacityGbps(gbps)
				samples++
				if capacityLogEnabled && samples%8 == 0 {
					log.Printf(
						"capacity sample=%.3f smoothed=%.3f busy=%.3f selection=%.3f",
						gbps,
						proto.CapacityGbps(),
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

// capacityFromCwndRtt 把 cwnd（字节）和 RTT（微秒）折算成 Gbps。
// cwnd*8 bit / (rtt µs) -> 乘 1e6 / 1e9 得 Gbps，即 cwnd*8/(rtt*1000)。
func capacityFromCwndRtt(cwndBytes uint64, rttUs uint32) (float64, bool) {
	if cwndBytes == 0 || rttUs == 0 {
		return 0, false
	}
	gbps := float64(cwndBytes) * 8 / (float64(rttUs) * 1000)
	if gbps <= 0 || math.IsNaN(gbps) || math.IsInf(gbps, 0) {
		return 0, false
	}
	return gbps, true
}
