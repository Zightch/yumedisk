package gateway

import (
	"errors"
	"time"

	"yumedisk/server/internal/heartbeat"
)

var errLinkHeartbeatTimeout = errors.New("gateway heartbeat timeout")

func newLinkHeartbeatWatchdog(timeout time.Duration) *heartbeat.Watchdog {
	return heartbeat.New(timeout, errLinkHeartbeatTimeout)
}
