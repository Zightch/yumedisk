package imgplugin

import "unsafe"

// imgPluginDesc mirrors struct img_plugin_desc in mkfs/include/img/img_plugin.h.
// On every 64-bit target it is 32 bytes: 4+4+8+4+4+8.
type imgPluginDesc struct {
	ABIVersion     uint32
	StructSize     uint32
	Extensions     **byte
	ExtensionCount uint32
	Reserved       uint32
	Open           uintptr
}

// imgOpenRequest mirrors img_open_request. On every 64-bit target it is 40
// bytes: 8+4+4+8+8+8.
type imgOpenRequest struct {
	Path            *byte
	OpenFlags       uint32
	SectorSize      uint32
	CreateSizeBytes uint64
	Reserved        unsafe.Pointer
	ReservedSize    uint64
}

// imgOpenResult mirrors img_open_result. It is 8 bytes on every 64-bit
// target: 4+4.
type imgOpenResult struct {
	StructSize uint32
	ImageState uint32
}

// imgIO mirrors struct img_io. It is 64 bytes on every 64-bit target:
// 8 bytes for context and size_bytes followed by six pointers.
type imgIO struct {
	Context   uintptr
	SizeBytes uint64
	ReadAt    uintptr
	WriteAt   uintptr
	FillRange uintptr
	Resize    uintptr
	Flush     uintptr
	Close     uintptr
}

func (io *imgIO) isComplete() bool {
	return io.ReadAt != 0 && io.WriteAt != 0 && io.FillRange != 0 &&
		io.Resize != 0 && io.Flush != 0 && io.Close != 0
}

type pluginEntryFunc func() unsafe.Pointer
type pluginOpenFunc func(*imgOpenRequest, *imgIO, *imgOpenResult) int32
type pluginReadAtFunc func(*imgIO, uint64, unsafe.Pointer, uintptr) int32
type pluginWriteAtFunc func(*imgIO, uint64, unsafe.Pointer, uintptr) int32
type pluginFlushFunc func(*imgIO) int32
type pluginCloseFunc func(*imgIO)
