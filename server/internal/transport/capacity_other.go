//go:build !windows && !linux

package transport

import "net"

func deliveredBytesFromTCP(*net.TCPConn) (uint64, bool) {
	return 0, false
}
