//go:build windows

package transport

import (
	"net"
	"syscall"
	"unsafe"
)

// SIO_TCP_INFO 是 Windows 的 TCP_INFO 控制码（_WSAIOW(IOC_VENDOR, 39)）。
// 输入是一个 DWORD 版本号（v0 = 0），输出是 88 字节的 TCP_INFO_v0。
const sioTCPInfo = 0xD8000027

const (
	tcpInfoV0Size      = 88
	tcpInfoBytesOutOff = 48
)

// deliveredBytesFromTCP 返回该连接累计发送的字节数（TCP_INFO_v0.BytesOut）。
// 250 ms 差分得到发送方向的已交付速率；背压时发送速率≈瓶颈速率。
func deliveredBytesFromTCP(conn *net.TCPConn) (uint64, bool) {
	raw, err := conn.SyscallConn()
	if err != nil {
		return 0, false
	}
	buffer := make([]byte, tcpInfoV0Size)
	version := uint32(0)
	var returned uint32
	var ioctlErr error
	if err := raw.Control(func(fd uintptr) {
		ioctlErr = syscall.WSAIoctl(
			syscall.Handle(fd),
			sioTCPInfo,
			(*byte)(unsafe.Pointer(&version)),
			4,
			&buffer[0],
			uint32(len(buffer)),
			&returned,
			nil,
			0,
		)
	}); err != nil {
		return 0, false
	}
	if ioctlErr != nil || returned < tcpInfoBytesOutOff+8 {
		return 0, false
	}
	return *(*uint64)(unsafe.Pointer(&buffer[tcpInfoBytesOutOff])), true
}
