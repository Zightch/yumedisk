//go:build linux

package transport

import (
	"net"
	"syscall"
	"unsafe"
)

func capacityGbpsFromTCP(conn *net.TCPConn) (float64, bool) {
	raw, err := conn.SyscallConn()
	if err != nil {
		return 0, false
	}
	var info syscall.TCPInfo
	var ok bool
	if err := raw.Control(func(fd uintptr) {
		size := uint32(unsafe.Sizeof(info))
		_, _, errno := syscall.Syscall6(
			syscall.SYS_GETSOCKOPT,
			fd,
			uintptr(syscall.IPPROTO_TCP),
			uintptr(syscall.TCP_INFO),
			uintptr(unsafe.Pointer(&info)),
			uintptr(unsafe.Pointer(&size)),
			0,
		)
		ok = errno == 0
	}); err != nil {
		return 0, false
	}
	if !ok {
		return 0, false
	}
	// Linux 的 tcpi_snd_cwnd 是报文段数，不是字节；乘以 MSS 才是 BDP 字节数。
	if info.Snd_cwnd == 0 || info.Snd_mss == 0 {
		return 0, false
	}
	return capacityFromCwndRtt(uint64(info.Snd_cwnd)*uint64(info.Snd_mss), info.Rtt)
}
