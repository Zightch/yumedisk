package byteio

import (
	"runtime"
	"sync"
	"testing"
	"time"
	"unsafe"
)

type blockedFlush struct {
	*testMemory
	entered, resume chan struct{}
}

func (m *blockedFlush) Flush() error {
	close(m.entered)
	<-m.resume
	return nil
}

func TestIndependentExportsDrainSeparately(t *testing.T) {
	m := &blockedFlush{&testMemory{data: make([]byte, 1)}, make(chan struct{}), make(chan struct{})}
	a, err := Export(m)
	if err != nil {
		t.Fatal(err)
	}
	b, err := Export(m.testMemory)
	if err != nil {
		t.Fatal(err)
	}
	view, err := FromC(a)
	if err != nil {
		t.Fatal(err)
	}
	finished := make(chan error, 1)
	go func() { finished <- view.Flush() }()
	<-m.entered
	freed := make(chan error, 1)
	go func() { freed <- Free(b) }()
	select {
	case err := <-freed:
		if err != nil {
			t.Error(err)
		}
	case <-time.After(3 * time.Second):
		t.Error("unrelated Free blocked by active callback")
	}
	close(m.resume)
	if err := <-finished; err != nil {
		t.Error(err)
	}
	if err := Free(a); err != nil {
		t.Error(err)
	}
}

type testMemory struct {
	mu        sync.Mutex
	data      []byte
	readOnly  bool
	failRead  bool
	failWrite bool
	failFill  bool
	failFlush bool
	panics    bool
	flushes   int
}

func (m *testMemory) SizeBytes() uint64 {
	m.mu.Lock()
	defer m.mu.Unlock()
	return uint64(len(m.data))
}

func (m *testMemory) ReadAt(offset uint64, buffer []byte) error {
	if m.panics {
		panic("injected")
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.failRead {
		return statusError(StatusIOError)
	}
	if err := validateRange(uint64(len(m.data)), offset, uint64(len(buffer))); err != nil {
		return err
	}
	if len(buffer) == 0 {
		return nil
	}
	copy(buffer, m.data[offset:offset+uint64(len(buffer))])
	return nil
}

func (m *testMemory) WriteAt(offset uint64, data []byte) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if err := validateRange(uint64(len(m.data)), offset, uint64(len(data))); err != nil {
		return err
	}
	if len(data) == 0 {
		return nil
	}
	if m.readOnly {
		return statusError(StatusReadOnly)
	}
	if m.failWrite {
		return statusError(StatusIOError)
	}
	copy(m.data[offset:offset+uint64(len(data))], data)
	return nil
}

func (m *testMemory) FillRange(offset, length uint64, value byte) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if err := validateRange(uint64(len(m.data)), offset, length); err != nil {
		return err
	}
	if length == 0 {
		return nil
	}
	if m.readOnly {
		return statusError(StatusReadOnly)
	}
	if m.failFill {
		return statusError(StatusIOError)
	}
	for i := offset; i < offset+length; i++ {
		m.data[i] = value
	}
	return nil
}

func (m *testMemory) Flush() error {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.flushes++
	if m.failFlush {
		return statusError(StatusIOError)
	}
	return nil
}

func TestExportImportRoundTrip(t *testing.T) {
	mem := &testMemory{data: make([]byte, 64)}
	ptr, err := Export(mem)
	if err != nil {
		t.Fatal(err)
	}
	view, err := FromC(ptr)
	if err != nil {
		t.Fatal(err)
	}
	if view.SizeBytes() != 64 {
		t.Fatalf("size = %d", view.SizeBytes())
	}
	if err := view.WriteAt(5, []byte("hello")); err != nil {
		t.Fatal(err)
	}
	if err := view.FillRange(1, 3, 0xAA); err != nil {
		t.Fatal(err)
	}
	got := make([]byte, 5)
	if err := view.ReadAt(5, got); err != nil {
		t.Fatal(err)
	}
	if string(got) != "hello" {
		t.Fatalf("got %q", got)
	}
	if err := view.Flush(); err != nil {
		t.Fatal(err)
	}
	if mem.flushes != 1 {
		t.Fatalf("flushes = %d", mem.flushes)
	}
	if StatusOf(view.WriteAt(65, []byte{1})) != StatusOutOfRange {
		t.Fatal("expected out of range")
	}
	if StatusOf(view.ReadAt(^uint64(0), []byte{1})) != StatusOutOfRange {
		t.Fatal("expected overflow out of range")
	}
	if err := view.ReadAt(64, nil); err != nil {
		t.Fatal(err)
	}
	if err := view.WriteAt(64, []byte{}); err != nil {
		t.Fatal(err)
	}
	if err := Free(ptr); err != nil {
		t.Fatal(err)
	}
	if StatusOf(Free(ptr)) != StatusInvalidState {
		t.Fatal("double free must be rejected without dereferencing")
	}
}

func TestReadOnlyZeroLengthAndPrecedence(t *testing.T) {
	mem := &testMemory{data: make([]byte, 16), readOnly: true}
	ptr, err := Export(mem)
	if err != nil {
		t.Fatal(err)
	}
	defer Free(ptr)
	view, _ := FromC(ptr)
	if StatusOf(view.WriteAt(0, []byte{})) != StatusOK {
		t.Fatal("zero length write on slow read-only must be OK")
	}
	if StatusOf(view.FillRange(16, 0, 9)) != StatusOK {
		t.Fatal("zero length fill at tail must be OK")
	}
	if StatusOf(view.WriteAt(17, []byte{})) != StatusOutOfRange {
		t.Fatal("out of range has priority over zero length")
	}
	if StatusOf(view.FillRange(0, 1, 9)) != StatusReadOnly {
		t.Fatal("non-zero fill on read-only")
	}
}

func TestFailuresAndPanicsDoNotReportSuccess(t *testing.T) {
	mem := &testMemory{data: make([]byte, 16), failRead: true, failWrite: true, failFill: true, failFlush: true}
	ptr, err := Export(mem)
	if err != nil {
		t.Fatal(err)
	}
	view, _ := FromC(ptr)
	if StatusOf(view.ReadAt(0, make([]byte, 4))) != StatusIOError {
		t.Fatal("read failure")
	}
	if StatusOf(view.WriteAt(0, []byte{1})) != StatusIOError {
		t.Fatal("write failure")
	}
	if StatusOf(view.FillRange(0, 1, 1)) != StatusIOError {
		t.Fatal("fill failure")
	}
	if StatusOf(view.Flush()) != StatusIOError {
		t.Fatal("flush failure")
	}
	Free(ptr)
	mem2 := &testMemory{data: make([]byte, 16), panics: true}
	ptr2, _ := Export(mem2)
	view2, _ := FromC(ptr2)
	if StatusOf(view2.ReadAt(0, make([]byte, 4))) != StatusIOError {
		t.Fatal("panic must become IO error")
	}
	Free(ptr2)
}

func TestInvalidHeaderRejected(t *testing.T) {
	if _, err := FromC(nil); StatusOf(err) != StatusInvalidArgument {
		t.Fatal("nil must fail")
	}
	mem := &testMemory{data: make([]byte, 8)}
	ptr, _ := Export(mem)
	raw := (*rawByteIO)(ptr)
	raw.AbiVersion = 2
	if _, err := FromC(ptr); StatusOf(err) != StatusInvalidArgument {
		t.Fatal("wrong ABI must fail")
	}
	raw.AbiVersion = ABI_VERSION
	raw.Flush = 0
	if _, err := FromC(ptr); StatusOf(err) != StatusInvalidArgument {
		t.Fatal("missing callback must fail")
	}
	raw.Flush = cbFlush
	Free(ptr)
}

func TestConcurrentGCAlive(t *testing.T) {
	mem := &testMemory{data: make([]byte, 4096)}
	ptr, err := Export(mem)
	if err != nil {
		t.Fatal(err)
	}
	view, _ := FromC(ptr)
	var wg sync.WaitGroup
	for worker := byte(0); worker < 4; worker++ {
		wg.Add(1)
		go func(w byte) {
			defer wg.Done()
			for i := 0; i < 200; i++ {
				offset := uint64(w)*512 + uint64(i%16)*8
				payload := []byte{w + 1, w + 1, w + 1, w + 1, w + 1, w + 1, w + 1, w + 1}
				if err := view.WriteAt(offset, payload); err != nil {
					t.Error(err)
					return
				}
				runtime.GC()
				got := make([]byte, 8)
				if err := view.ReadAt(offset, got); err != nil {
					t.Error(err)
					return
				}
			}
		}(worker)
	}
	wg.Wait()
	if err := Free(ptr); err != nil {
		t.Fatal(err)
	}
}

func TestLayoutAndNativeMemory(t *testing.T) {
	if rawSize != 56 || unsafe.Sizeof(rawByteIO{}) != 56 {
		t.Fatalf("size = %d", rawSize)
	}
	mem := &testMemory{data: make([]byte, 8)}
	ptr, err := Export(mem)
	if err != nil {
		t.Fatal(err)
	}
	raw := (*rawByteIO)(ptr)
	if raw.Context == 0 {
		t.Fatal("handle context must be non-zero integer")
	}
	// Context is an integer handle, not a pointer into the Go heap.
	if raw.Context >= uintptr(ptr) && raw.Context < uintptr(ptr)+uintptr(rawSize) {
		t.Fatal("context overlaps descriptor")
	}
	Free(ptr)
}
