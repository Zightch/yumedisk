//go:build linux && (amd64 || arm64)

package transport

import (
	"net"
	"syscall"
	"unsafe"
)

// tcpInfoLinux 是内核 struct tcp_info 的扩展布局。Go 标准库的
// syscall.TCPInfo 只覆盖前 104 字节（到 tcpi_total_retrans），
// tcpi_bytes_acked 在 +120。内核 ABI 只追加字段，前缀偏移稳定。
type tcpInfoLinux struct {
	syscall.TCPInfo
	PacingRate    uint64
	MaxPacingRate uint64
	BytesAcked    uint64
	BytesReceived uint64
	SegsOut       uint32
	SegsIn        uint32
	NotSentBytes  uint32
	MinRTT        uint32
	DataSegsIn    uint32
	DataSegsOut   uint32
	DeliveryRate  uint64
}

const tcpInfoBytesAckedOffset = 120

// deliveredBytesFromTCP 返回该连接累计被确认的字节数。
// 250 ms 差分得到发送方向的已交付速率；app-limited 时读低（保守）。
func deliveredBytesFromTCP(conn *net.TCPConn) (uint64, bool) {
	raw, err := conn.SyscallConn()
	if err != nil {
		return 0, false
	}
	var info tcpInfoLinux
	var ok bool
	var length uint32
	if err := raw.Control(func(fd uintptr) {
		length = uint32(unsafe.Sizeof(info))
		_, _, errno := syscall.Syscall6(
			syscall.SYS_GETSOCKOPT,
			fd,
			uintptr(syscall.IPPROTO_TCP),
			uintptr(syscall.TCP_INFO),
			uintptr(unsafe.Pointer(&info)),
			uintptr(unsafe.Pointer(&length)),
			0,
		)
		ok = errno == 0
	}); err != nil {
		return 0, false
	}
	if !ok || length < tcpInfoBytesAckedOffset+8 {
		return 0, false
	}
	return info.BytesAcked, true
}
