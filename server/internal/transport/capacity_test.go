package transport

import (
	"math"
	"net"
	"testing"
	"time"
)

func TestCapacityFromCwndRtt(t *testing.T) {
	// 64 KiB cwnd, 1 ms RTT -> 65536*8/(1000*1000) = 0.524 Gbps.
	gbps, ok := capacityFromCwndRtt(65536, 1000)
	if !ok || math.Abs(gbps-0.524288) > 0.0001 {
		t.Fatalf("capacityFromCwndRtt = %.6f, %v, want 0.524288, true", gbps, ok)
	}
	if _, ok := capacityFromCwndRtt(0, 1000); ok {
		t.Fatal("zero cwnd should be rejected")
	}
	if _, ok := capacityFromCwndRtt(65536, 0); ok {
		t.Fatal("zero rtt should be rejected")
	}
}

func TestCapacityGbpsFromTCPLoopback(t *testing.T) {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	go func() {
		conn, err := listener.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		buffer := make([]byte, 4096)
		_, _ = conn.Read(buffer)
		time.Sleep(100 * time.Millisecond)
	}()
	conn, err := net.Dial("tcp", listener.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	if _, err := conn.Write(make([]byte, 512)); err != nil {
		t.Fatal(err)
	}
	time.Sleep(50 * time.Millisecond)
	gbps, ok := capacityGbpsFromTCP(conn.(*net.TCPConn))
	if !ok {
		t.Skip("platform did not expose a TCP_INFO sample")
	}
	if gbps <= 0 {
		t.Fatalf("capacity = %.4f, want positive", gbps)
	}
}
