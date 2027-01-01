package storage

import (
	"bytes"
	"context"
	"errors"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/byteio"
)

func TestValidateAccessRequiresExactlyOneSourceAndMatchingCapacity(t *testing.T) {
	t.Parallel()

	cases := []struct {
		name   string
		access Access
		wantOK bool
	}{
		{"memory", NewMemoryAccess(make([]byte, 16), false), true},
		{"memory-readonly", NewMemoryAccess(make([]byte, 16), true), true},
		{"byteio", NewByteIOAccess(testMemory{size: 16}, false), true},
		{"both", Access{Region: make([]byte, 16), IO: testMemory{size: 16}, Size: 16}, false},
		{"neither", Access{Size: 16}, false},
		{"zero-size", NewMemoryAccess([]byte{}, false), false},
		{"memory-size-mismatch", Access{Region: make([]byte, 16), Size: 15}, false},
		{"byteio-size-mismatch", Access{IO: testMemory{size: 16}, Size: 15}, false},
		{"nil-byteio", Access{Size: 16}, false},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			err := ValidateAccess(tc.access)
			if (err == nil) != tc.wantOK {
				t.Fatalf("ValidateAccess error = %v, wantOK=%v", err, tc.wantOK)
			}
			if _, storeErr := NewStore(tc.access); (storeErr == nil) != tc.wantOK {
				t.Fatalf("NewStore error = %v, wantOK=%v", storeErr, tc.wantOK)
			}
		})
	}
}

func TestMemoryStoreFirstLastRangeFillAndReadOnly(t *testing.T) {
	t.Parallel()

	region := make([]byte, 32)
	for index := range region {
		if region[index] != 0 {
			t.Fatal("memory region must start zeroed")
		}
	}
	store, err := NewStore(NewMemoryAccess(region, false))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	if store.Size() != 32 || store.ReadOnly() {
		t.Fatalf("unexpected store metadata size=%d readOnly=%v", store.Size(), store.ReadOnly())
	}

	if err := store.WriteAt(0, []byte("HEAD")); err != nil {
		t.Fatal(err)
	}
	if err := store.WriteAt(28, []byte("TAIL")); err != nil {
		t.Fatal(err)
	}
	if err := store.FillRange(8, 4, 0xAA); err != nil {
		t.Fatal(err)
	}
	got := make([]byte, 32)
	if err := store.ReadAt(0, got); err != nil {
		t.Fatal(err)
	}
	if string(got[:4]) != "HEAD" || string(got[28:]) != "TAIL" || !bytes.Equal(got[8:12], []byte{0xAA, 0xAA, 0xAA, 0xAA}) {
		t.Fatalf("unexpected content: %x", got)
	}

	if err := store.ReadAt(32, nil); err != nil { // tail zero length
		t.Fatalf("tail zero-length read: %v", err)
	}
	if err := store.WriteAt(32, nil); err != nil {
		t.Fatalf("tail zero-length write: %v", err)
	}
	if err := store.FillRange(32, 0, 1); err != nil {
		t.Fatalf("tail zero-length fill: %v", err)
	}
	if err := store.ReadAt(33, nil); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("out-of-range zero length error = %v", err)
	}
	if err := store.ReadAt(30, make([]byte, 3)); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("out-of-range read error = %v", err)
	}
	if err := store.WriteAt(31, []byte("XX")); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("out-of-range write error = %v", err)
	}
	if err := store.FillRange(^uint64(0), 2, 1); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("overflow fill error = %v", err)
	}

	readOnly, err := NewStore(NewMemoryAccess(make([]byte, 16), true))
	if err != nil {
		t.Fatal(err)
	}
	defer readOnly.Close()
	if !readOnly.ReadOnly() {
		t.Fatal("expected read-only store")
	}
	if err := readOnly.WriteAt(0, []byte("X")); !errors.Is(err, ErrReadOnly) {
		t.Fatalf("read-only write error = %v", err)
	}
	if err := readOnly.FillRange(0, 1, 1); !errors.Is(err, ErrReadOnly) {
		t.Fatalf("read-only fill error = %v", err)
	}
	if err := readOnly.WriteAt(16, nil); err != nil {
		t.Fatalf("zero-length write on read-only: %v", err)
	}
	if err := readOnly.ReadAt(0, make([]byte, 1)); err != nil {
		t.Fatalf("read-only read: %v", err)
	}
}

func TestContextCancellationBeforeAndWhileWaitingOnGate(t *testing.T) {
	t.Parallel()

	provider := newBlockingByteIO()
	store, err := NewStore(NewByteIOAccess(provider, false))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()

	canceled, cancel := context.WithCancel(context.Background())
	cancel()
	if err := store.ReadAtContext(canceled, 0, make([]byte, 4)); !errors.Is(err, context.Canceled) {
		t.Fatalf("pre-canceled read error = %v", err)
	}
	if err := store.WriteAtContext(canceled, 0, []byte("ABCD")); !errors.Is(err, context.Canceled) {
		t.Fatalf("pre-canceled write error = %v", err)
	}

	readDone := make(chan error, 1)
	go func() { readDone <- store.ReadAt(0, make([]byte, 4)) }()
	provider.waitReadStarts(t, 1)

	waitedCtx, waitCancel := context.WithCancel(context.Background())
	writeDone := make(chan error, 1)
	go func() { writeDone <- store.WriteAtContext(waitedCtx, 0, []byte("ABCD")) }()
	provider.assertNoWriteStart(t)
	waitCancel()
	select {
	case err := <-writeDone:
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("write waiting on gate error = %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("write did not stop while waiting for gate")
	}
	provider.releaseReads(1)
	if err := <-readDone; err != nil {
		t.Fatalf("read failed: %v", err)
	}
}

func TestStoreConcurrentReadsWriteExclusionAndCloseDrain(t *testing.T) {
	t.Parallel()

	provider := newBlockingByteIO()
	store, err := NewStore(NewByteIOAccess(provider, false))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()

	readDone := make(chan error, 1)
	go func() { readDone <- store.ReadAt(0, make([]byte, 4)) }()
	provider.waitReadStarts(t, 1)

	secondRead := make(chan error, 1)
	go func() { secondRead <- store.ReadAt(4, make([]byte, 4)) }()
	provider.waitReadStarts(t, 1)
	if got := provider.maxConcurrentReads(); got < 2 {
		t.Fatalf("concurrent reads = %d, want >= 2", got)
	}

	closeDone := make(chan error, 1)
	go func() { closeDone <- store.Close() }()
	select {
	case err := <-closeDone:
		t.Fatalf("close returned while reads in flight: %v", err)
	case <-time.After(100 * time.Millisecond):
	}
	provider.releaseReads(2)
	if err := <-readDone; err != nil {
		t.Fatal(err)
	}
	if err := <-secondRead; err != nil {
		t.Fatal(err)
	}
	if err := <-closeDone; err != nil {
		t.Fatal(err)
	}
	if err := store.ReadAt(0, make([]byte, 1)); !errors.Is(err, ErrIOFailed) {
		t.Fatalf("read after close error = %v", err)
	}
	if provider.activeCalls() != 0 {
		t.Fatalf("provider still has active calls: %d", provider.activeCalls())
	}
}

func TestByteIOErrorMappingAndFlush(t *testing.T) {
	t.Parallel()

	provider := &faultByteIO{size: 16}
	store, err := NewStore(NewByteIOAccess(provider, false))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()

	provider.readErr = &byteio.Error{Status: byteio.StatusIOError}
	if err := store.ReadAt(0, make([]byte, 4)); !errors.Is(err, ErrIOFailed) {
		t.Fatalf("io error mapping = %v", err)
	}
	provider.readErr = &byteio.Error{Status: byteio.StatusOutOfRange}
	if err := store.ReadAt(0, make([]byte, 4)); !errors.Is(err, ErrOutOfRange) {
		t.Fatalf("range error mapping = %v", err)
	}
	provider.writeErr = &byteio.Error{Status: byteio.StatusReadOnly}
	if err := store.WriteAt(0, []byte{1}); !errors.Is(err, ErrReadOnly) {
		t.Fatalf("read-only mapping = %v", err)
	}
	provider.fillErr = &byteio.Error{Status: byteio.StatusUnsupported}
	if err := store.FillRange(0, 1, 2); !errors.Is(err, ErrIOFailed) {
		t.Fatalf("unsupported mapping = %v", err)
	}
	provider.flushErr = &byteio.Error{Status: byteio.StatusIOError}
	if err := store.Flush(); !errors.Is(err, ErrIOFailed) {
		t.Fatalf("flush error mapping = %v", err)
	}
	provider.flushErr = nil
	provider.readErr, provider.writeErr, provider.fillErr = nil, nil, nil
	if err := store.WriteAt(15, []byte{9}); err != nil {
		t.Fatalf("tail write: %v", err)
	}
	got := make([]byte, 1)
	if err := store.ReadAt(15, got); err != nil || got[0] != 9 {
		t.Fatalf("tail read = %v, %v", got, err)
	}
	if err := store.Flush(); err != nil {
		t.Fatalf("flush: %v", err)
	}
}

type testMemory struct {
	size uint64
}

func (m testMemory) SizeBytes() uint64                    { return m.size }
func (m testMemory) ReadAt(uint64, []byte) error          { return nil }
func (m testMemory) WriteAt(uint64, []byte) error         { return nil }
func (m testMemory) FillRange(uint64, uint64, byte) error { return nil }
func (m testMemory) Flush() error                         { return nil }

type faultByteIO struct {
	size              uint64
	data              []byte
	readErr, writeErr error
	fillErr, flushErr error
}

func (f *faultByteIO) SizeBytes() uint64 { return f.size }
func (f *faultByteIO) ReadAt(offset uint64, dst []byte) error {
	if f.readErr != nil {
		return f.readErr
	}
	if f.data == nil {
		f.data = make([]byte, f.size)
	}
	copy(dst, f.data[offset:offset+uint64(len(dst))])
	return nil
}
func (f *faultByteIO) WriteAt(offset uint64, src []byte) error {
	if f.writeErr != nil {
		return f.writeErr
	}
	if f.data == nil {
		f.data = make([]byte, f.size)
	}
	copy(f.data[offset:offset+uint64(len(src))], src)
	return nil
}
func (f *faultByteIO) FillRange(_, _ uint64, _ byte) error { return f.fillErr }
func (f *faultByteIO) Flush() error                        { return f.flushErr }

type blockingByteIO struct {
	readPermit  chan struct{}
	writePermit chan struct{}
	readStarted chan struct{}
	writeStart  chan struct{}
	reads       atomic.Int32
	writes      atomic.Int32
	maxReads    atomic.Int32
	maxWrites   atomic.Int32
	active      atomic.Int32
}

func newBlockingByteIO() *blockingByteIO {
	return &blockingByteIO{
		readPermit:  make(chan struct{}),
		writePermit: make(chan struct{}),
		readStarted: make(chan struct{}, 8),
		writeStart:  make(chan struct{}, 8),
	}
}

func (b *blockingByteIO) SizeBytes() uint64 { return 64 }

func (b *blockingByteIO) ReadAt(_ uint64, dst []byte) error {
	b.active.Add(1)
	defer b.active.Add(-1)
	current := b.reads.Add(1)
	b.maxReads.Store(maxInt32(b.maxReads.Load(), current))
	b.readStarted <- struct{}{}
	<-b.readPermit
	b.reads.Add(-1)
	clear(dst)
	return nil
}

func (b *blockingByteIO) WriteAt(_ uint64, _ []byte) error {
	b.active.Add(1)
	defer b.active.Add(-1)
	current := b.writes.Add(1)
	b.maxWrites.Store(maxInt32(b.maxWrites.Load(), current))
	b.writeStart <- struct{}{}
	<-b.writePermit
	b.writes.Add(-1)
	return nil
}

func (b *blockingByteIO) FillRange(_, _ uint64, _ byte) error { return b.WriteAt(0, nil) }
func (b *blockingByteIO) Flush() error                        { return nil }

func (b *blockingByteIO) releaseReads(count int) {
	for i := 0; i < count; i++ {
		b.readPermit <- struct{}{}
	}
}

func (b *blockingByteIO) waitReadStarts(t *testing.T, count int) {
	t.Helper()
	for i := 0; i < count; i++ {
		select {
		case <-b.readStarted:
		case <-time.After(2 * time.Second):
			t.Fatal("timed out waiting for read start")
		}
	}
}

func (b *blockingByteIO) assertNoWriteStart(t *testing.T) {
	t.Helper()
	select {
	case <-b.writeStart:
		t.Fatal("write started while reads held the gate")
	case <-time.After(100 * time.Millisecond):
	}
}

func (b *blockingByteIO) maxConcurrentReads() int32 { return b.maxReads.Load() }
func (b *blockingByteIO) activeCalls() int32        { return b.active.Load() }

func maxInt32(a, b int32) int32 {
	if a > b {
		return a
	}
	return b
}
