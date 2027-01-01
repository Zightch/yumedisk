package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"

	"github.com/ebitengine/purego"

	"yumedisk/byteio"
)

const (
	flagReadOnly   = 1 << 0
	flagFailRead   = 1 << 1
	flagFailWrite  = 1 << 2
	flagFailFill   = 1 << 3
	flagFailFlush  = 1 << 4
	flagShortRead  = 1 << 5
	flagShortWrite = 1 << 6
)

type provider struct {
	lib *providerLib
}

func (p *provider) create(size uint64, flags uint32) (unsafe.Pointer, error) {
	r1, _, _ := purego.SyscallN(p.lib.create, uintptr(size), uintptr(flags))
	ptr := *(*unsafe.Pointer)(unsafe.Pointer(&r1))
	if ptr == nil {
		return nil, fmt.Errorf("provider create returned null")
	}
	return ptr, nil
}

func (p *provider) destroy(ptr unsafe.Pointer) {
	_, _, _ = purego.SyscallN(p.lib.destroy, uintptr(ptr))
}

func fail(name string) {
	fmt.Printf("FAIL %s\n", name)
	os.Exit(1)
}

func check(cond bool, name string) {
	if !cond {
		fail(name)
	}
}

func pass(name string) {
	fmt.Printf("PASS %s\n", name)
}

func makeView(p *provider, size uint64, flags uint32) (byteio.ByteIO, unsafe.Pointer, error) {
	raw, err := p.create(size, flags)
	if err != nil {
		return nil, nil, err
	}
	view, err := byteio.FromC(raw)
	if err != nil {
		p.destroy(raw)
		return nil, nil, err
	}
	return view, raw, nil
}

func rawCallNullReadWrite(raw unsafe.Pointer) bool {
	// Exercise the provider callbacks directly with a null buffer and non-zero
	// length: the provider must reject it with INVALID_ARGUMENT.
	base := (*[56]byte)(raw)
	fnRead := *(*uintptr)(unsafe.Pointer(&base[24]))
	fnWrite := *(*uintptr)(unsafe.Pointer(&base[32]))
	r1, _, _ := purego.SyscallN(fnRead, uintptr(raw), 0, 0, 1)
	ok := byteio.Status(int32(r1)) == byteio.StatusInvalidArgument
	r2, _, _ := purego.SyscallN(fnWrite, uintptr(raw), 0, 0, 1)
	return ok && byteio.Status(int32(r2)) == byteio.StatusInvalidArgument
}

func run(p *provider, path string) {
	check(unsafe.Sizeof([56]byte{}) == 56, "layout")
	io, rawPtr, err := makeView(p, 64, 0)
	if err != nil {
		fmt.Fprintln(os.Stderr, "create:", err)
		fail("layout")
	}
	check(io.SizeBytes() == 64, "layout")
	// Validate the raw descriptor header through the public layout offsets.
	descriptor := unsafe.Slice((*byte)(rawPtr), 56)
	check(binary.LittleEndian.Uint32(descriptor[0:4]) == byteio.ABI_VERSION, "layout")
	check(binary.LittleEndian.Uint32(descriptor[4:8]) == 56, "layout")
	pass("layout")

	buffer := make([]byte, 128)
	for i := range buffer {
		buffer[i] = 0xFF
	}
	check(io.ReadAt(0, buffer[:64]) == nil, "initial_read")
	for _, b := range buffer[:64] {
		check(b == 0, "initial_read")
	}
	pass("initial_read")

	data := make([]byte, 10)
	for i := range data {
		data[i] = byte(0x10 + i)
	}
	check(io.WriteAt(3, data) == nil, "unaligned_cross_write")
	check(io.ReadAt(0, buffer[:20]) == nil, "unaligned_cross_write")
	for i := 0; i < 20; i++ {
		var expected byte
		if i >= 3 && i < 13 {
			expected = byte(0x10 + i - 3)
		}
		check(buffer[i] == expected, "unaligned_cross_write")
	}
	check(io.FillRange(13, 7, 0xA5) == nil, "fill_sentinel")
	check(io.ReadAt(10, buffer[:14]) == nil, "fill_sentinel")
	check(buffer[0] == data[7] && buffer[1] == data[8] && buffer[2] == data[9], "fill_sentinel")
	check(buffer[3] == 0xA5 && buffer[9] == 0xA5, "fill_sentinel")
	check(buffer[10] == 0 && buffer[13] == 0, "fill_sentinel")
	pass("unaligned_cross_write")
	pass("fill_sentinel")

	check(io.ReadAt(64, nil) == nil, "zero_and_range")
	check(io.WriteAt(64, nil) == nil, "zero_and_range")
	check(io.FillRange(64, 0, 0x7F) == nil, "zero_and_range")
	check(byteio.StatusOf(io.ReadAt(65, []byte{})) == byteio.StatusOutOfRange, "zero_and_range")
	check(byteio.StatusOf(io.WriteAt(64, []byte{1})) == byteio.StatusOutOfRange, "zero_and_range")
	check(byteio.StatusOf(io.ReadAt(^uint64(0), []byte{1})) == byteio.StatusOutOfRange, "zero_and_range")
	check(byteio.StatusOf(io.WriteAt(1, buffer[:4])) == byteio.StatusOK, "zero_and_range")
	check(byteio.StatusOf(io.FillRange(64, 1, 0)) == byteio.StatusOutOfRange, "zero_and_range")
	check(rawCallNullReadWrite(rawPtr), "zero_and_range")
	pass("zero_and_range")
	p.destroy(rawPtr)

	{
		ro, raw, err := makeView(p, 32, flagReadOnly)
		check(err == nil, "readonly")
		check(byteio.StatusOf(ro.WriteAt(0, []byte{1, 2, 3, 4})) == byteio.StatusReadOnly, "readonly")
		check(byteio.StatusOf(ro.FillRange(0, 4, 9)) == byteio.StatusReadOnly, "readonly")
		check(ro.WriteAt(32, nil) == nil, "readonly")
		check(ro.FillRange(32, 0, 9) == nil, "readonly")
		check(byteio.StatusOf(ro.WriteAt(33, nil)) == byteio.StatusOutOfRange, "readonly")
		got := []byte{1, 1, 1, 1}
		check(ro.ReadAt(0, got) == nil && got[0] == 0, "readonly")
		p.destroy(raw)
		pass("readonly")
	}

	{
		fault := func(flags uint32, name string, action func(byteio.ByteIO) error) {
			view, raw, err := makeView(p, 32, flags)
			check(err == nil, name)
			check(byteio.StatusOf(action(view)) == byteio.StatusIOError, name)
			p.destroy(raw)
		}
		scratch := make([]byte, 8)
		fault(flagFailRead, "faults", func(v byteio.ByteIO) error { return v.ReadAt(0, scratch) })
		fault(flagFailWrite, "faults", func(v byteio.ByteIO) error { return v.WriteAt(0, scratch) })
		fault(flagFailFill, "faults", func(v byteio.ByteIO) error { return v.FillRange(0, 8, 1) })
		fault(flagFailFlush, "faults", func(v byteio.ByteIO) error { return v.Flush() })
		fault(flagShortRead, "faults", func(v byteio.ByteIO) error { return v.ReadAt(0, scratch) })
		fault(flagShortWrite, "faults", func(v byteio.ByteIO) error { return v.WriteAt(0, scratch) })
		pass("faults")
	}

	{
		io, raw, err := makeView(p, 32, 0)
		check(err == nil, "flush_order")
		check(io.WriteAt(0, []byte{1, 1, 1, 1}) == nil, "flush_order")
		check(io.FillRange(4, 4, 0x22) == nil, "flush_order")
		check(io.WriteAt(8, []byte{3, 3}) == nil, "flush_order")
		check(io.WriteAt(0, []byte{2, 2, 2, 2}) == nil, "flush_order")
		check(io.Flush() == nil, "flush_order")
		got := make([]byte, 10)
		check(io.ReadAt(0, got) == nil, "flush_order")
		check(got[0] == 2 && got[3] == 2 && got[4] == 0x22 && got[7] == 0x22 && got[8] == 3 && got[9] == 3, "flush_order")
		p.destroy(raw)
		pass("flush_order")
	}

	{
		io, raw, err := makeView(p, 2048, 0)
		check(err == nil, "concurrency")
		var wg sync.WaitGroup
		var failed atomic.Bool
		for worker := uint64(0); worker < 4; worker++ {
			wg.Add(1)
			go func(worker uint64) {
				defer wg.Done()
				region := worker * 256
				value := byte(worker + 1)
				pattern := bytes.Repeat([]byte{0xCC}, 8)
				got := make([]byte, 8)
				for i := uint64(0); i < 60; i++ {
					slot := region + (i%8)*8
					if err := io.FillRange(region, 256, value); err != nil {
						failed.Store(true)
						return
					}
					if err := io.WriteAt(slot, pattern); err != nil {
						failed.Store(true)
						return
					}
					runtime.GC()
					if err := io.ReadAt(slot, got); err != nil {
						failed.Store(true)
						return
					}
					if !bytes.Equal(got, pattern) {
						failed.Store(true)
						return
					}
				}
				if err := io.FillRange(region, 256, value); err != nil {
					failed.Store(true)
					return
				}
				if err := io.WriteAt(region, pattern); err != nil {
					failed.Store(true)
				}
			}(worker)
		}
		wg.Wait()
		check(!failed.Load(), "concurrency")
		for worker := uint64(0); worker < 4; worker++ {
			region := make([]byte, 256)
			check(io.ReadAt(worker*256, region) == nil, "concurrency")
			for i := 0; i < 8; i++ {
				check(region[i] == 0xCC, "concurrency")
			}
			for i := 8; i < 256; i++ {
				check(region[i] == byte(worker+1), "concurrency")
			}
		}
		check(io.Flush() == nil, "concurrency")
		p.destroy(raw)
		pass("concurrency")
	}

	{
		original, raw, err := makeView(p, 32, 0)
		check(err == nil, "lifecycle")
		copyBuf := make([]byte, 56)
		copy(copyBuf, unsafe.Slice((*byte)(raw), 56))
		copyView, err := byteio.FromC(unsafe.Pointer(&copyBuf[0]))
		check(err == nil, "lifecycle")
		check(copyView.SizeBytes() == 32, "lifecycle")
		check(original.WriteAt(0, []byte("original")) == nil, "lifecycle")
		out := make([]byte, 8)
		check(copyView.ReadAt(0, out) == nil, "lifecycle")
		check(string(out) == "original", "lifecycle")
		check(copyView.WriteAt(8, []byte("copycopy")) == nil, "lifecycle")
		check(original.ReadAt(8, out) == nil, "lifecycle")
		check(string(out) == "copycopy", "lifecycle")
		p.destroy(raw)
		runtime.KeepAlive(copyBuf)
		runtime.KeepAlive(copyView)
		pass("lifecycle")
	}

	{
		real, raw, err := makeView(p, 16, 0)
		check(err == nil, "abi_validation")
		if _, err := byteio.FromC(nil); byteio.StatusOf(err) != byteio.StatusInvalidArgument {
			fail("abi_validation")
		}
		copyBuf := make([]byte, 56)
		copy(copyBuf, unsafe.Slice((*byte)(raw), 56))
		binary.LittleEndian.PutUint32(copyBuf[0:4], 99)
		if _, err := byteio.FromC(unsafe.Pointer(&copyBuf[0])); byteio.StatusOf(err) != byteio.StatusInvalidArgument {
			fail("abi_validation")
		}
		copyBuf2 := make([]byte, 56)
		copy(copyBuf2, unsafe.Slice((*byte)(raw), 56))
		binary.LittleEndian.PutUint32(copyBuf2[4:8], 32)
		if _, err := byteio.FromC(unsafe.Pointer(&copyBuf2[0])); byteio.StatusOf(err) != byteio.StatusInvalidArgument {
			fail("abi_validation")
		}
		copyBuf3 := make([]byte, 56)
		copy(copyBuf3, unsafe.Slice((*byte)(raw), 56))
		for i := 48; i < 56; i++ {
			copyBuf3[i] = 0
		}
		if _, err := byteio.FromC(unsafe.Pointer(&copyBuf3[0])); byteio.StatusOf(err) != byteio.StatusInvalidArgument {
			fail("abi_validation")
		}
		check(real.Flush() == nil, "abi_validation")
		p.destroy(raw)
		pass("abi_validation")
	}
}

func main() {
	if len(os.Args) != 2 {
		fmt.Fprintf(os.Stderr, "usage: %s <provider-library>\n", os.Args[0])
		os.Exit(2)
	}
	lib, err := loadProvider(os.Args[1])
	if err != nil {
		fmt.Fprintf(os.Stderr, "load failed: %v\n", err)
		os.Exit(2)
	}
	p := &provider{lib: lib}
	run(p, os.Args[1])
	lib.close()
	fmt.Printf("MATRIX_OK go-consumer %s\n", os.Args[1])
}
