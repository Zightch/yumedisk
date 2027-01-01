package gateway

import (
	"context"
	"net"
	"testing"

	"yumedisk/server/internal/config"
)

func TestGatewayRuntimeReleasesClientListenerWhenStorerListenFails(t *testing.T) {
	clientAddr := reserveGatewayLocalAddr(t)
	occupied, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer occupied.Close()
	storerAddr := occupied.Addr().String()

	runtime, err := NewRuntime(config.GatewayConfig{
		Client: config.GatewayClientConfig{ListenAddr: clientAddr},
		Storer: config.GatewayStorerConfig{
			ListenAddr:   storerAddr,
			GatewayToken: "token",
		},
	})
	if err != nil {
		t.Fatalf("new gateway runtime: %v", err)
	}
	err = runtime.Run(context.Background())
	if err == nil {
		t.Fatal("occupied storer listen address must fail")
	}
	listener, listenErr := net.Listen("tcp", clientAddr)
	if listenErr != nil {
		t.Fatalf("client listener was not released after partial startup failure: %v", listenErr)
	}
	_ = listener.Close()
}
