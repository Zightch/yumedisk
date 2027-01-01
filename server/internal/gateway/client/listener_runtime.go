package client

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"sync"

	"yumedisk/server/internal/bootstrap"
)

func ServeClientListener(
	ctx context.Context,
	listener net.Listener,
	logPrefix string,
	nextConnectionID func() uint64,
	serveAccepted func(context.Context, uint64, net.Conn),
) error {
	ctx, cancel := context.WithCancel(ctx)
	var connections sync.WaitGroup
	defer connections.Wait()
	defer listener.Close()
	defer cancel()

	listener = bootstrap.LimitListener(listener, bootstrap.DefaultMaxAcceptedConnections)
	defer context.AfterFunc(ctx, func() { _ = listener.Close() })()
	for {
		conn, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			var netErr net.Error
			if errors.As(err, &netErr) && netErr.Temporary() {
				log.Printf("temporary %s accept error: %v", logPrefix, err)
				continue
			}
			return fmt.Errorf("accept %s connection: %w", logPrefix, err)
		}

		connectionID := nextConnectionID()
		connections.Add(1)
		go func() {
			defer connections.Done()
			serveAccepted(ctx, connectionID, conn)
		}()
	}
}
