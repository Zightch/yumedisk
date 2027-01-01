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

// byteioRaw mirrors struct byteio from byteio/include/byteio.h. On 64-bit
// targets it is 56 bytes: 4+4+8+8+4*8.
type byteioRaw struct {
	AbiVersion uint32
	StructSize uint32
	Context    uintptr
	SizeBytes  uint64
	ReadAt     uintptr
	WriteAt    uintptr
	FillRange  uintptr
	Flush      uintptr
}

// imgInstance mirrors ABI 2 struct img_instance. On 64-bit targets it is 88
// bytes: context(8)+embedded byteio(56)+resize(8)+image_state(8)+close(8).
type imgInstance struct {
	Context    uintptr
	IO         byteioRaw
	Resize     uintptr
	ImageState uintptr
	Close      uintptr
}

func (instance *imgInstance) isComplete() bool {
	return instance.Resize != 0 && instance.ImageState != 0 && instance.Close != 0 &&
		instance.IO.AbiVersion == 1 && instance.IO.StructSize == 56 &&
		instance.IO.ReadAt != 0 && instance.IO.WriteAt != 0 &&
		instance.IO.FillRange != 0 && instance.IO.Flush != 0
}

type pluginEntryFunc func() unsafe.Pointer
type pluginOpenFunc func(*imgOpenRequest, *imgInstance, *imgOpenResult) int32
type pluginReadAtFunc func(*byteioRaw, uint64, unsafe.Pointer, uintptr) int32
type pluginWriteAtFunc func(*byteioRaw, uint64, unsafe.Pointer, uintptr) int32
type pluginFillRangeFunc func(*byteioRaw, uint64, uint64, uint8) int32
type pluginFlushFunc func(*byteioRaw) int32
type pluginCloseFunc func(*imgInstance)
