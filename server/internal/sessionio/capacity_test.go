package sessionio

import (
	"net"
	"testing"
	"time"
)

func TestDeliveredBytesFromTCPLoopback(t *testing.T) {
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

	first, ok := deliveredBytesFromTCP(conn.(*net.TCPConn))
	if !ok {
		t.Skip("platform did not expose delivered bytes")
	}
	if _, err := conn.Write(make([]byte, 4096)); err != nil {
		t.Fatal(err)
	}
	time.Sleep(50 * time.Millisecond)
	second, ok := deliveredBytesFromTCP(conn.(*net.TCPConn))
	if !ok || second <= first {
		t.Fatalf("delivered bytes did not increase: first=%d second=%d ok=%v", first, second, ok)
	}
}
