package main

import (
	"bytes"
	"fmt"
	"os"
	"runtime"
	"sync"
	"unsafe"

	"github.com/ebitengine/purego"

	"yumedisk/byteio"
)

const (
	flagFailFlush = 1 << 4
	flagGCStress  = 1 << 7
)

type cacheLib struct {
	handle  uintptr
	config  uintptr
	create  uintptr
	byteio  uintptr
	flush   uintptr
	dirty   uintptr
	stop    uintptr
	destroy uintptr
}

func loadCache(path string) (*cacheLib, error) {
	handle, err := openLibrary(path)
	if err != nil {
		return nil, err
	}
	lib := &cacheLib{handle: handle}
	symbols := []struct {
		name string
		dst  *uintptr
	}{
		{"yumedisk_cache_config_default", &lib.config},
		{"yumedisk_cache_create", &lib.create},
		{"yumedisk_cache_byteio", &lib.byteio},
		{"yumedisk_cache_flush", &lib.flush},
		{"yumedisk_cache_is_dirty", &lib.dirty},
		{"yumedisk_cache_stop", &lib.stop},
		{"yumedisk_cache_destroy", &lib.destroy},
	}
	for _, item := range symbols {
		addr, err := lookupSymbol(handle, item.name)
		if err != nil {
			closeLibrary(handle)
			return nil, err
		}
		*item.dst = addr
	}
	return lib, nil
}

func callStatus(r1 uintptr) byteio.Status { return byteio.Status(int32(r1)) }

func check(cond bool, name string) {
	if !cond {
		fmt.Printf("FAIL %s\n", name)
		os.Exit(1)
	}
}

func pass(name string) { fmt.Printf("PASS %s\n", name) }

func makeCache(layer *cacheLib, provider *providerLib, lowerFlag uint32) (*cacheLib, unsafe.Pointer, byteio.ByteIO, uintptr, byteio.ByteIO) {
	var config [80]byte
	r1, _, _ := purego.SyscallN(layer.config, uintptr(unsafe.Pointer(&config[0])))
	check(callStatus(r1) == byteio.StatusOK, "config_default")
	*(*uint32)(unsafe.Pointer(&config[8])) = 4096
	*(*uint64)(unsafe.Pointer(&config[16])) = 64
	*(*uint64)(unsafe.Pointer(&config[24])) = 64
	*(*uint64)(unsafe.Pointer(&config[32])) = 60000
	*(*uint64)(unsafe.Pointer(&config[40])) = 30000
	*(*uint64)(unsafe.Pointer(&config[48])) = 64 * 1024
	*(*uint64)(unsafe.Pointer(&config[56])) = 16 * 1024
	*(*uint32)(unsafe.Pointer(&config[64])) = 0
	*(*uint32)(unsafe.Pointer(&config[68])) = 0
	*(*uint32)(unsafe.Pointer(&config[72])) = 0
	runtime.KeepAlive(config)
	pass("config_default")

	r1, _, _ = purego.SyscallN(provider.create, uintptr(65536), uintptr(lowerFlag))
	lowerRaw := *(*unsafe.Pointer)(unsafe.Pointer(&r1))
	check(lowerRaw != nil, "create")
	lower, err := byteio.FromC(lowerRaw)
	check(err == nil, "create")
	var instance uintptr
	r, _, _ := purego.SyscallN(layer.create, uintptr(lowerRaw), uintptr(unsafe.Pointer(&config[0])), uintptr(unsafe.Pointer(&instance)))
	check(callStatus(r) == byteio.StatusOK && instance != 0, "create")
	var cacheRaw uintptr
	r, _, _ = purego.SyscallN(layer.byteio, instance, uintptr(unsafe.Pointer(&cacheRaw)))
	check(callStatus(r) == byteio.StatusOK && cacheRaw != 0, "create")
	cache, err := byteio.FromC(*(*unsafe.Pointer)(unsafe.Pointer(&cacheRaw)))
	check(err == nil, "create")
	check(cache.SizeBytes() == 65536, "create")
	pass("create")
	return layer, lowerRaw, lower, instance, cache
}

func run(provider *providerLib, layer *cacheLib) {
	_, lowerRaw, lower, instance, cache := makeCache(layer, provider, flagGCStress)

	data := bytes.Repeat([]byte{0x33}, 40)
	check(cache.WriteAt(7, data) == nil, "rw_fill")
	got := make([]byte, 40)
	check(cache.ReadAt(7, got) == nil && bytes.Equal(got, data), "rw_fill")
	runtime.GC()
	check(cache.FillRange(500, 123, 0x5A) == nil, "rw_fill")
	got = make([]byte, 123)
	check(cache.ReadAt(500, got) == nil && bytes.Equal(got, bytes.Repeat([]byte{0x5A}, 123)), "rw_fill")
	lowerGot := make([]byte, 40)
	check(lower.ReadAt(7, lowerGot) == nil && bytes.Equal(lowerGot, make([]byte, 40)), "rw_fill")
	r1, _, _ := purego.SyscallN(layer.dirty, instance)
	check(int32(r1) == 1, "rw_fill")
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 5; i++ {
			runtime.GC()
		}
	}()
	for i := 0; i < 20; i++ {
		payload := []byte{byte(i), 2, 3, 4, 5, 6, 7, 8}
		check(cache.WriteAt(uint64(1000+i*8), payload) == nil, "rw_fill")
		got := make([]byte, 8)
		check(cache.ReadAt(uint64(1000+i*8), got) == nil && bytes.Equal(got, payload), "rw_fill")
	}
	wg.Wait()
	pass("rw_fill")

	check(cache.Flush() == nil, "flush_lower_content")
	r1, _, _ = purego.SyscallN(layer.dirty, instance)
	check(int32(r1) == 0, "flush_lower_content")
	lowerGot = make([]byte, 40)
	check(lower.ReadAt(7, lowerGot) == nil && bytes.Equal(lowerGot, data), "flush_lower_content")
	pass("flush_lower_content")

	r1, _, _ = purego.SyscallN(layer.stop, instance)
	check(callStatus(r1) == byteio.StatusOK, "stop_and_stale")
	check(byteio.StatusOf(cache.ReadAt(0, make([]byte, 1))) == byteio.StatusInvalidState, "stop_and_stale")
	check(byteio.StatusOf(cache.WriteAt(0, []byte{1})) == byteio.StatusInvalidState, "stop_and_stale")
	check(byteio.StatusOf(cache.Flush()) == byteio.StatusInvalidState, "stop_and_stale")
	r1, _, _ = purego.SyscallN(layer.stop, instance)
	check(callStatus(r1) == byteio.StatusInvalidState, "stop_and_stale")
	pass("stop_and_stale")

	var cacheRaw uintptr
	purego.SyscallN(layer.destroy, instance)
	r1, _, _ = purego.SyscallN(layer.byteio, instance, uintptr(unsafe.Pointer(&cacheRaw)))
	check(callStatus(r1) == byteio.StatusInvalidState, "destroy_and_stale")
	purego.SyscallN(layer.destroy, instance)
	pass("destroy_and_stale")
	purego.SyscallN(provider.destroy, uintptr(lowerRaw))

	// Lower flush failure must be propagated after drain.
	r1, _, _ = purego.SyscallN(provider.create, uintptr(65536), uintptr(flagFailFlush|flagGCStress))
	lowerRaw2 := *(*unsafe.Pointer)(unsafe.Pointer(&r1))
	check(lowerRaw2 != nil, "flush_failure")
	lower2, err := byteio.FromC(lowerRaw2)
	check(err == nil, "flush_failure")
	var config [80]byte
	r1, _, _ = purego.SyscallN(layer.config, uintptr(unsafe.Pointer(&config[0])))
	check(callStatus(r1) == byteio.StatusOK, "flush_failure")
	*(*uint32)(unsafe.Pointer(&config[8])) = 4096
	*(*uint64)(unsafe.Pointer(&config[16])) = 64
	*(*uint64)(unsafe.Pointer(&config[24])) = 64
	*(*uint64)(unsafe.Pointer(&config[32])) = 60000
	*(*uint64)(unsafe.Pointer(&config[40])) = 30000
	*(*uint64)(unsafe.Pointer(&config[48])) = 64 * 1024
	*(*uint64)(unsafe.Pointer(&config[56])) = 16 * 1024
	var instance2 uintptr
	r, _, _ := purego.SyscallN(layer.create, uintptr(lowerRaw2), uintptr(unsafe.Pointer(&config[0])), uintptr(unsafe.Pointer(&instance2)))
	check(callStatus(r) == byteio.StatusOK && instance2 != 0, "flush_failure")
	var cacheRaw2 uintptr
	r, _, _ = purego.SyscallN(layer.byteio, instance2, uintptr(unsafe.Pointer(&cacheRaw2)))
	check(callStatus(r) == byteio.StatusOK, "flush_failure")
	cache2, _ := byteio.FromC(*(*unsafe.Pointer)(unsafe.Pointer(&cacheRaw2)))
	check(cache2.WriteAt(12, []byte{1, 2, 3, 4, 5, 6, 7, 8}) == nil, "flush_failure")
	check(byteio.StatusOf(cache2.Flush()) == byteio.StatusIOError, "flush_failure")
	got = make([]byte, 8)
	check(lower2.ReadAt(12, got) == nil && bytes.Equal(got, []byte{1, 2, 3, 4, 5, 6, 7, 8}), "flush_failure")
	purego.SyscallN(layer.stop, instance2)
	purego.SyscallN(layer.destroy, instance2)
	purego.SyscallN(provider.destroy, uintptr(lowerRaw2))
	pass("flush_failure")

	var badInstance uintptr
	r, _, _ = purego.SyscallN(layer.create, 0, uintptr(unsafe.Pointer(&config[0])), uintptr(unsafe.Pointer(&badInstance)))
	check(callStatus(r) == byteio.StatusInvalidArgument, "entry_validation")
	r, _, _ = purego.SyscallN(layer.byteio, 0, uintptr(unsafe.Pointer(&cacheRaw)))
	check(callStatus(r) == byteio.StatusInvalidArgument, "entry_validation")
	pass("entry_validation")
}

func main() {
	if len(os.Args) != 3 {
		fmt.Fprintf(os.Stderr, "usage: %s <provider-go-lib> <cache-rust-lib>\n", os.Args[0])
		os.Exit(2)
	}
	provider, err := loadProvider(os.Args[1])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	layer, err := loadCache(os.Args[2])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	run(provider, layer)
	closeLibrary(layer.handle)
	provider.close()
	fmt.Println("LAYER_OK go-cache-go")
}
