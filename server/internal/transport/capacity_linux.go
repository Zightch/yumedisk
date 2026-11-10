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
	return capacityFromCwndRtt(info.Snd_cwnd, info.Rtt)
}
