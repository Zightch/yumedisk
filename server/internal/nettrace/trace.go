package nettrace

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"yumedisk/server/internal/proto"
)

const (
	tracePathEnv    = "YUMEDISK_TRACE_PATH"
	traceProcessEnv = "YUMEDISK_TRACE_PROCESS"
)

type Event struct {
	TSUnixNS          int64  `json:"ts_unix_ns"`
	Process           string `json:"process"`
	Source            string `json:"source"`
	Event             string `json:"event"`
	ConnID            uint64 `json:"conn_id"`
	Queue             string `json:"queue"`
	Direction         string `json:"direction"`
	PayloadBytes      int    `json:"payload_bytes"`
	OpCode            uint8  `json:"op_code"`
	Flags             uint8  `json:"flags"`
	StatusCode        uint16 `json:"status_code"`
	RequestID         uint64 `json:"request_id"`
	SessionID         uint64 `json:"session_id"`
	RouteConnectionID uint64 `json:"route_connection_id"`
	UpstreamSessionID uint64 `json:"upstream_session_id"`
	GatewaySessionID  uint64 `json:"gateway_session_id"`
	Note              string `json:"note"`
}

type recorder struct {
	process string
	file    *os.File
	enc     *json.Encoder
	mu      sync.Mutex
}

var (
	initOnce sync.Once
	current  *recorder
)

func Enabled() bool {
	initRecorder()
	return current != nil
}

func Record(event Event) {
	initRecorder()
	if current == nil {
		return
	}

	event.TSUnixNS = time.Now().UnixNano()
	if event.Process == "" {
		event.Process = current.process
	}

	current.mu.Lock()
	defer current.mu.Unlock()
	_ = current.enc.Encode(event)
}

func ObservePayload(
	source string,
	eventName string,
	connID uint64,
	queue string,
	direction string,
	payload []byte,
) {
	event := Event{
		Source:       source,
		Event:        eventName,
		ConnID:       connID,
		Queue:        queue,
		Direction:    direction,
		PayloadBytes: len(payload),
	}
	if header, err := proto.ParseHeader(payload); err == nil {
		event.OpCode = header.OpCode
		event.Flags = header.Flags
		event.StatusCode = header.StatusCode
		event.RequestID = header.RequestID
		event.SessionID = header.SessionID
	} else {
		event.Note = "parse_header_failed"
	}
	Record(event)
}

func initRecorder() {
	initOnce.Do(func() {
		path := strings.TrimSpace(os.Getenv(tracePathEnv))
		if path == "" {
			return
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return
		}
		file, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
		if err != nil {
			return
		}
		process := strings.TrimSpace(os.Getenv(traceProcessEnv))
		if process == "" {
			process = "server"
		}
		current = &recorder{
			process: process,
			file:    file,
			enc:     json.NewEncoder(file),
		}
	})
}
