package client

import (
	"errors"
	"time"

	"yumedisk/server/internal/heartbeat"
)

const clientHeartbeatTimeout = 10 * time.Second

var errConnHeartbeatTimeout = errors.New("client heartbeat timeout")

func newClientHeartbeatWatchdog(timeout time.Duration) *heartbeat.Watchdog {
	return heartbeat.New(timeout, errConnHeartbeatTimeout)
}
