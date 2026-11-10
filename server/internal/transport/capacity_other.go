//go:build !windows && !linux

package transport

import "net"

func capacityGbpsFromTCP(*net.TCPConn) (float64, bool) {
	return 0, false
}
