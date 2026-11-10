// tcpdelay 是端到端 A/B 用的 TCP 中继：给每条连接的两个方向各加固定单向延迟，
// 可选限速。用来在没有真实 LAN 的机器上模拟链路 RTT。
package main

import (
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"sync"
	"time"
)

func main() {
	listen := flag.String("listen", "127.0.0.1:9737", "监听地址")
	upstream := flag.String("upstream", "127.0.0.1:9736", "上游 storer 地址")
	delayMS := flag.Float64("delay-ms", 0.5, "单向延迟（毫秒）")
	rateMbps := flag.Float64("rate-mbps", 0, "两个方向的统一限速（Mbps，0 表示不限）")
	rateUpMbps := flag.Float64("rate-up-mbps", 0, "客户端→服务端限速（Mbps，0 表示用 rate-mbps）")
	rateDownMbps := flag.Float64("rate-down-mbps", 0, "服务端→客户端限速（Mbps，0 表示用 rate-mbps）")
	flag.Parse()

	if *rateUpMbps == 0 {
		*rateUpMbps = *rateMbps
	}
	if *rateDownMbps == 0 {
		*rateDownMbps = *rateMbps
	}

	listener, err := net.Listen("tcp", *listen)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("tcpdelay listening=%s upstream=%s delay=%.2fms rate-up=%.0fMbps rate-down=%.0fMbps",
		*listen, *upstream, *delayMS, *rateUpMbps, *rateDownMbps)
	for {
		client, err := listener.Accept()
		if err != nil {
			log.Printf("accept: %v", err)
			continue
		}
		go handle(client, *upstream, *delayMS, *rateUpMbps, *rateDownMbps)
	}
}

func handle(client net.Conn, upstream string, delayMS, rateUpMbps, rateDownMbps float64) {
	server, err := net.Dial("tcp", upstream)
	if err != nil {
		_ = client.Close()
		return
	}
	var wait sync.WaitGroup
	wait.Add(2)
	go func() {
		defer wait.Done()
		// 客户端 → 服务端。
		pump(server, client, delayMS, rateUpMbps)
	}()
	go func() {
		defer wait.Done()
		// 服务端 → 客户端。
		pump(client, server, delayMS, rateDownMbps)
	}()
	wait.Wait()
	_ = client.Close()
	_ = server.Close()
}

func pump(dst, src net.Conn, delayMS, rateMbps float64) {
	defer dst.Close()
	buffer := make([]byte, 60*1024)
	baseDelay := time.Duration(delayMS * float64(time.Millisecond))
	var bytesPerSecond float64
	if rateMbps > 0 {
		bytesPerSecond = rateMbps * 1024 * 1024 / 8
	}
	for {
		n, err := src.Read(buffer)
		if n > 0 {
			wait := baseDelay
			if bytesPerSecond > 0 {
				// 按本块字节数补足发送时间，模拟带宽上限。
				needed := time.Duration(float64(n) / bytesPerSecond * float64(time.Second))
				if needed > wait {
					wait = needed
				}
			}
			time.Sleep(wait)
			if _, writeErr := dst.Write(buffer[:n]); writeErr != nil {
				return
			}
		}
		if err != nil {
			if err != io.EOF {
				fmt.Printf("pump: %v\n", err)
			}
			return
		}
	}
}
