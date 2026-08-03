package transport

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestTraceRingsKeepControlCapacityIndependentFromData(t *testing.T) {
	data := newTraceRing(1)
	control := newTraceRing(1)
	event := traceEvent{kind: "data_queue"}
	if !data.push(event) {
		t.Fatal("first data event should be accepted")
	}
	if data.push(event) {
		t.Fatal("full data ring should report a dropped event")
	}
	if data.dropped != 1 {
		t.Fatalf("unexpected data drop count: %d", data.dropped)
	}
	if !control.push(traceEvent{kind: "control_queue"}) {
		t.Fatal("control ring should accept its own event")
	}
	if control.dropped != 0 {
		t.Fatalf("unexpected control drop count: %d", control.dropped)
	}
}

func TestTraceRecorderFlushesEventsOnDropMarker(t *testing.T) {
	directory := t.TempDir()
	t.Setenv(networkTraceEnv, directory)
	recorder := newTraceRecorder("trace-test")
	recorder.record(traceEvent{kind: "control_queue", requestID: 7}, true)
	recorder.recordDropMarker()
	recorder.flushForDrop(200 * time.Millisecond)
	if snapshot := recorder.snapshot(); snapshot.Written < 2 {
		t.Fatalf("trace worker did not write events: %+v", snapshot)
	}
	recorder.close()

	paths, err := filepath.Glob(filepath.Join(directory, "network-trace-*.log"))
	if err != nil || len(paths) != 1 {
		t.Fatalf("unexpected trace files: paths=%v err=%v", paths, err)
	}
	content, err := os.ReadFile(paths[0])
	if err != nil {
		t.Fatalf("read trace file: %v", err)
	}
	if !strings.Contains(string(content), "drop_marker") {
		t.Fatalf("drop marker missing from trace: %s", content)
	}
}
