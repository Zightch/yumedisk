//go:build linux && !amd64 && !arm64

package transport

import "net"

// 其他 Linux 架构上 tcp_info 的对齐可能不同，暂不提供已交付字节采样。
func deliveredBytesFromTCP(*net.TCPConn) (uint64, bool) {
	return 0, false
}
