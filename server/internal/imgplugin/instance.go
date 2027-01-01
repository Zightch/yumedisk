package imgplugin

import (
	"fmt"
	"runtime"
	"sync"
	"unsafe"

	"yumedisk/byteio"
)

// Instance owns one opened plugin img_instance and its module reference. The
// embedded standard byteio descriptor is exposed through the public Go
// binding; management close and module unload happen only through Close.
type Instance struct {
	image   *imgInstance
	io      byteio.ByteIO
	size    uint64
	module  *pluginModule
	closeFn pluginCloseFunc

	mu     sync.Mutex
	closed bool
}

func (i *Instance) ByteIO() byteio.ByteIO {
	if i == nil {
		return nil
	}
	return i.io
}

func (i *Instance) SizeBytes() uint64 {
	if i == nil {
		return 0
	}
	return i.size
}

// Close invokes the plugin management close once and releases the retained
// module reference. Callers must flush and stop all ByteIO calls first.
func (i *Instance) Close() error {
	if i == nil {
		return nil
	}
	i.mu.Lock()
	defer i.mu.Unlock()
	if i.closed {
		return nil
	}
	i.closed = true
	if i.closeFn != nil {
		i.closeFn(i.image)
	}
	i.closeFn = nil
	i.io = nil
	i.image = nil
	if i.module != nil {
		i.module.release()
		i.module = nil
	}
	return nil
}

func pluginOpenError(plugin *Plugin, path string, status int32, imageState ImageState) error {
	return &OpenError{
		Plugin:     plugin.Name,
		PluginFile: plugin.FileName,
		Path:       path,
		Status:     status,
		ImageState: imageState,
	}
}

func openPlugin(plugin *Plugin, path string, readOnly bool) (*Opened, error) {
	if plugin == nil {
		return nil, fmt.Errorf("%w: missing plugin", ErrOpenFailed)
	}
	if pathContainsNUL(path) {
		return nil, fmt.Errorf("%w: path contains NUL", ErrFileNotFound)
	}
	pathBytes := make([]byte, len(path)+1)
	copy(pathBytes, path)
	flags := OpenFlagOpenExisting
	if readOnly {
		flags |= OpenFlagReadOnly
	}
	request := imgOpenRequest{
		Path:            &pathBytes[0],
		OpenFlags:       flags,
		SectorSize:      0,
		CreateSizeBytes: 0,
	}
	image := new(imgInstance)
	result := imgOpenResult{
		StructSize: uint32(unsafe.Sizeof(imgOpenResult{})),
		ImageState: uint32(ImageStateUnknown),
	}
	status := plugin.open(&request, image, &result)
	runtime.KeepAlive(pathBytes)
	runtime.KeepAlive(&request)
	runtime.KeepAlive(&result)
	if status != StatusOK {
		closeRejectedInstance(image)
		return nil, pluginOpenError(plugin, path, status, imageStateFromRaw(result.ImageState))
	}
	if !image.isComplete() {
		closeRejectedInstance(image)
		return nil, fmt.Errorf(
			"%w: plugin %s (%s) returned an incomplete img_instance for %s",
			ErrOpenFailed,
			plugin.Name,
			plugin.FileName,
			path,
		)
	}
	ioView, err := byteio.FromC(unsafe.Pointer(&image.IO))
	if err != nil {
		closeRejectedInstance(image)
		return nil, fmt.Errorf(
			"%w: plugin %s (%s) returned invalid byteio for %s: %v",
			ErrOpenFailed,
			plugin.Name,
			plugin.FileName,
			path,
			err,
		)
	}
	plugin.module.retain()
	return &Opened{
		Format:     plugin.Name,
		Extensions: append([]string(nil), plugin.Extensions...),
		PluginFile: plugin.FileName,
		Source:     FormatSourcePlugin,
		Instance: &Instance{
			image:   image,
			io:      ioView,
			size:    image.IO.SizeBytes,
			module:  plugin.module,
			closeFn: newCloseFunc(image.Close),
		},
	}, nil
}

func closeRejectedInstance(image *imgInstance) {
	if image == nil || image.Close == 0 {
		return
	}
	if closeFn := newCloseFunc(image.Close); closeFn != nil {
		closeFn(image)
	}
}

func pathContainsNUL(path string) bool {
	for index := 0; index < len(path); index++ {
		if path[index] == 0 {
			return true
		}
	}
	return false
}
