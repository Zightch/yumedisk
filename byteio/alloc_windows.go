//go:build windows

package byteio

import (
	"errors"
	"syscall"
	"unsafe"
)

var (
	kernel32ByteIO       = syscall.NewLazyDLL("kernel32.dll")
	procGetProcessHeap   = kernel32ByteIO.NewProc("GetProcessHeap")
	procHeapAlloc        = kernel32ByteIO.NewProc("HeapAlloc")
	procHeapFree         = kernel32ByteIO.NewProc("HeapFree")
)

const heapZeroMemory = 0x00000008

func allocNative(size uintptr) (unsafe.Pointer, error) {
	heap, _, _ := procGetProcessHeap.Call()
	if heap == 0 {
		return nil, errors.New("byteio: GetProcessHeap failed")
	}
	ptr, _, _ := procHeapAlloc.Call(heap, heapZeroMemory, size)
	if ptr == 0 {
		return nil, errors.New("byteio: HeapAlloc failed")
	}
	return unsafe.Pointer(ptr), nil
}

func freeNative(ptr unsafe.Pointer, _ uintptr) {
	heap, _, _ := procGetProcessHeap.Call()
	if heap != 0 && ptr != nil {
		_, _, _ = procHeapFree.Call(heap, 0, uintptr(ptr))
	}
}
