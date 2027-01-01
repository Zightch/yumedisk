// Package byteio is the Go binding of the ByteIO standard (ABI version 1).
//
// The Go interface is only used inside Go components. FromC validates a
// foreign descriptor and calls its function pointers through purego; Export
// publishes a Go implementation through native memory and integer handles so
// no Go object pointer is ever retained by a foreign module. The package does
// not require cgo, which keeps server builds at CGO_ENABLED=0.
package byteio

import (
	"errors"
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"

	"github.com/ebitengine/purego"
)

const ABI_VERSION uint32 = 1

type Status int32

const (
	StatusOK              Status = 0
	StatusInvalidArgument Status = 1
	StatusOutOfRange      Status = 2
	StatusReadOnly        Status = 3
	StatusIOError         Status = 4
	StatusUnsupported     Status = 5
	StatusInvalidState    Status = 6
)

func (s Status) String() string {
	switch s {
	case StatusOK:
		return "ok"
	case StatusInvalidArgument:
		return "invalid-argument"
	case StatusOutOfRange:
		return "out-of-range"
	case StatusReadOnly:
		return "read-only"
	case StatusIOError:
		return "io-error"
	case StatusUnsupported:
		return "unsupported"
	case StatusInvalidState:
		return "invalid-state"
	default:
		return fmt.Sprintf("status-%d", int32(s))
	}
}

// Error carries a ByteIO status code.
type Error struct {
	Status Status
}

func (e *Error) Error() string { return "byteio: " + e.Status.String() }

func statusError(status Status) error {
	if status == StatusOK {
		return nil
	}
	return &Error{Status: status}
}

// StatusOf returns StatusOK for nil and the carried ByteIO status otherwise.
func StatusOf(err error) Status {
	if err == nil {
		return StatusOK
	}
	var carried *Error
	if errors.As(err, &carried) {
		return carried.Status
	}
	return StatusIOError
}

// ByteIO is the in-language access interface.
type ByteIO interface {
	SizeBytes() uint64
	ReadAt(offset uint64, buffer []byte) error
	WriteAt(offset uint64, data []byte) error
	FillRange(offset uint64, length uint64, value byte) error
	Flush() error
}

// rawByteIO mirrors struct byteio in include/byteio.h on 64-bit targets.
type rawByteIO struct {
	AbiVersion uint32
	StructSize uint32
	Context    uintptr
	SizeBytes  uint64
	ReadAt     uintptr
	WriteAt    uintptr
	FillRange  uintptr
	Flush      uintptr
}

const rawSize = unsafe.Sizeof(rawByteIO{})

const (
	offAbiVersion = unsafe.Offsetof(rawByteIO{}.AbiVersion)
	offStructSize = unsafe.Offsetof(rawByteIO{}.StructSize)
	offContext    = unsafe.Offsetof(rawByteIO{}.Context)
	offSizeBytes  = unsafe.Offsetof(rawByteIO{}.SizeBytes)
	offReadAt     = unsafe.Offsetof(rawByteIO{}.ReadAt)
	offWriteAt    = unsafe.Offsetof(rawByteIO{}.WriteAt)
	offFillRange  = unsafe.Offsetof(rawByteIO{}.FillRange)
	offFlush      = unsafe.Offsetof(rawByteIO{}.Flush)
)

const abiSupported = unsafe.Sizeof(uintptr(0)) == 8 && rawSize == 56

func init() {
	if unsafe.Sizeof(uintptr(0)) != 8 {
		return
	}
	if rawSize != 56 ||
		offAbiVersion != 0 || offStructSize != 4 || offContext != 8 ||
		offSizeBytes != 16 || offReadAt != 24 || offWriteAt != 32 ||
		offFillRange != 40 || offFlush != 48 {
		panic("byteio: ABI layout mismatch; 64-bit target required")
	}
}

// Supported reports whether this build can exchange the version 1 C ABI
// descriptor. The in-language ByteIO interface remains usable on 32-bit
// targets without importing or exporting foreign descriptors.
func Supported() bool { return abiSupported }

func validateRange(size, offset, length uint64) error {
	if offset > size || length > size-offset {
		return statusError(StatusOutOfRange)
	}
	return nil
}

func validateRaw(raw *rawByteIO) error {
	if raw == nil ||
		raw.AbiVersion != ABI_VERSION ||
		raw.StructSize != uint32(rawSize) ||
		raw.ReadAt == 0 || raw.WriteAt == 0 ||
		raw.FillRange == 0 || raw.Flush == 0 {
		return statusError(StatusInvalidArgument)
	}
	return nil
}

// Imported wraps a foreign byteio descriptor without owning it.
type Imported struct {
	raw *rawByteIO
}

// FromC validates ptr and returns a Go view. Copies of this wrapper do not
// extend the provider lifetime; stop calls before destroying the provider.
func FromC(ptr unsafe.Pointer) (ByteIO, error) {
	if !abiSupported {
		return nil, statusError(StatusUnsupported)
	}
	raw := (*rawByteIO)(ptr)
	if err := validateRaw(raw); err != nil {
		return nil, err
	}
	return &Imported{raw: raw}, nil
}

func (i *Imported) SizeBytes() uint64 {
	return i.raw.SizeBytes
}

func (i *Imported) ReadAt(offset uint64, buffer []byte) error {
	if err := validateRange(i.raw.SizeBytes, offset, uint64(len(buffer))); err != nil {
		return err
	}
	if len(buffer) == 0 {
		return nil
	}
	r1, _, _ := purego.SyscallN(
		i.raw.ReadAt,
		uintptr(unsafe.Pointer(i.raw)),
		uintptr(offset),
		uintptr(unsafe.Pointer(&buffer[0])),
		uintptr(len(buffer)),
	)
	runtime.KeepAlive(i)
	runtime.KeepAlive(buffer)
	return statusError(Status(int32(r1)))
}

func (i *Imported) WriteAt(offset uint64, data []byte) error {
	if err := validateRange(i.raw.SizeBytes, offset, uint64(len(data))); err != nil {
		return err
	}
	if len(data) == 0 {
		return nil
	}
	r1, _, _ := purego.SyscallN(
		i.raw.WriteAt,
		uintptr(unsafe.Pointer(i.raw)),
		uintptr(offset),
		uintptr(unsafe.Pointer(&data[0])),
		uintptr(len(data)),
	)
	runtime.KeepAlive(i)
	runtime.KeepAlive(data)
	return statusError(Status(int32(r1)))
}

func (i *Imported) FillRange(offset, length uint64, value byte) error {
	if err := validateRange(i.raw.SizeBytes, offset, length); err != nil {
		return err
	}
	if length == 0 {
		return nil
	}
	r1, _, _ := purego.SyscallN(
		i.raw.FillRange,
		uintptr(unsafe.Pointer(i.raw)),
		uintptr(offset),
		uintptr(length),
		uintptr(value),
	)
	runtime.KeepAlive(i)
	return statusError(Status(int32(r1)))
}

func (i *Imported) Flush() error {
	r1, _, _ := purego.SyscallN(i.raw.Flush, uintptr(unsafe.Pointer(i.raw)))
	runtime.KeepAlive(i)
	return statusError(Status(int32(r1)))
}

type exported struct {
	impl  ByteIO
	calls sync.WaitGroup
}

var (
	callbacksOnce sync.Once
	cbRead        uintptr
	cbWrite       uintptr
	cbFill        uintptr
	cbFlush       uintptr

	registryMu   sync.RWMutex
	registry     = make(map[uintptr]*exported)
	nativeExport = make(map[unsafe.Pointer]uintptr)
	nextHandle   atomic.Uint64
)

func initCallbacks() {
	callbacksOnce.Do(func() {
		cbRead = purego.NewCallback(callbackRead)
		cbWrite = purego.NewCallback(callbackWrite)
		cbFill = purego.NewCallback(callbackFill)
		cbFlush = purego.NewCallback(callbackFlush)
	})
}

// Register the call while the handle is still visible. A provider may call
// another exported object, so no registry lock may span the actual I/O.
func invoke(raw *rawByteIO, offset, length uintptr, op func(ByteIO) error, flush bool) (status uintptr) {
	defer func() {
		if recover() != nil {
			status = uintptr(StatusIOError)
		}
	}()
	if validateRaw(raw) != nil {
		return uintptr(StatusInvalidArgument)
	}
	registryMu.RLock()
	entry := registry[raw.Context]
	if entry != nil {
		entry.calls.Add(1)
	}
	registryMu.RUnlock()
	if entry == nil {
		return uintptr(StatusInvalidState)
	}
	defer entry.calls.Done()
	if !flush {
		if err := validateRange(raw.SizeBytes, uint64(offset), uint64(length)); err != nil {
			return uintptr(StatusOf(err))
		}
		if length == 0 {
			return uintptr(StatusOK)
		}
	}
	return uintptr(StatusOf(op(entry.impl)))
}

func transfer(self *rawByteIO, offset uintptr, data *byte, length uintptr, write bool) uintptr {
	return invoke(self, offset, length, func(io ByteIO) error {
		if data == nil {
			return statusError(StatusInvalidArgument)
		}
		if int(length) < 0 {
			return statusError(StatusOutOfRange)
		}
		buffer := unsafe.Slice(data, int(length))
		if write {
			return io.WriteAt(uint64(offset), buffer)
		}
		return io.ReadAt(uint64(offset), buffer)
	}, false)
}

func callbackRead(self *rawByteIO, offset uintptr, data *byte, length uintptr) uintptr {
	return transfer(self, offset, data, length, false)
}

func callbackWrite(self *rawByteIO, offset uintptr, data *byte, length uintptr) uintptr {
	return transfer(self, offset, data, length, true)
}

func callbackFill(self *rawByteIO, offset, length, value uintptr) uintptr {
	return invoke(self, offset, length, func(io ByteIO) error {
		return io.FillRange(uint64(offset), uint64(length), byte(value))
	}, false)
}

func callbackFlush(self *rawByteIO) uintptr {
	return invoke(self, 0, 0, ByteIO.Flush, true)
}

// Export publishes a Go ByteIO to foreign callers. The returned pointer is a
// native-memory byteio descriptor whose context is an integer handle, never a
// Go pointer. Release it with Free after stopping all calls.
func Export(impl ByteIO) (unsafe.Pointer, error) {
	if !abiSupported {
		return nil, statusError(StatusUnsupported)
	}
	if impl == nil {
		return nil, statusError(StatusInvalidArgument)
	}
	initCallbacks()
	ptr, err := allocNative(rawSize)
	if err != nil {
		return nil, err
	}
	handle := nextHandle.Add(1)
	raw := (*rawByteIO)(ptr)
	*raw = rawByteIO{
		AbiVersion: ABI_VERSION,
		StructSize: uint32(rawSize),
		Context:    uintptr(handle),
		SizeBytes:  impl.SizeBytes(),
		ReadAt:     cbRead,
		WriteAt:    cbWrite,
		FillRange:  cbFill,
		Flush:      cbFlush,
	}
	registryMu.Lock()
	registry[uintptr(handle)] = &exported{impl: impl}
	nativeExport[ptr] = uintptr(handle)
	registryMu.Unlock()
	return ptr, nil
}

// Free releases a descriptor created by Export. It waits for in-flight
// callbacks to leave before deleting the handle and freeing native memory.
func Free(ptr unsafe.Pointer) error {
	if ptr == nil {
		return statusError(StatusInvalidArgument)
	}
	registryMu.Lock()
	handle, ok := nativeExport[ptr]
	if !ok {
		registryMu.Unlock()
		return statusError(StatusInvalidState)
	}
	entry := registry[handle]
	delete(nativeExport, ptr)
	delete(registry, handle)
	registryMu.Unlock()
	entry.calls.Wait()
	freeNative(ptr, rawSize)
	return nil
}
