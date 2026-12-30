package imgplugin

import (
	"fmt"
	"runtime"
	"strings"
	"sync"
	"unsafe"

	"yumedisk/server/internal/storage"
)

func mapPluginStatus(status int32, write bool) error {
	if status == StatusOK {
		return nil
	}
	detail := fmt.Sprintf("plugin status %s (%d)", statusText(status), status)
	switch status {
	case StatusInvalidArgument:
		return fmt.Errorf("%w: %s", storage.ErrOutOfRange, detail)
	case StatusUnsupported:
		if write {
			return fmt.Errorf("%w: %s", storage.ErrReadOnly, detail)
		}
		return fmt.Errorf("%w: %s", storage.ErrIOFailed, detail)
	default:
		return fmt.Errorf("%w: %s", storage.ErrIOFailed, detail)
	}
}

type pluginHandle struct {
	mu      sync.Mutex
	io      imgIO
	readAt  pluginReadAtFunc
	writeAt pluginWriteAtFunc
	flush   pluginFlushFunc
	closeFn pluginCloseFunc
	module  *pluginModule
	size    uint64
	closed  bool
}

var _ storage.Handle = (*pluginHandle)(nil)

func newPluginHandle(plugin *Plugin, io imgIO) *pluginHandle {
	plugin.module.retain()
	return &pluginHandle{
		io:      io,
		readAt:  newReadAtFunc(io.ReadAt),
		writeAt: newWriteAtFunc(io.WriteAt),
		flush:   newFlushFunc(io.Flush),
		closeFn: newCloseFunc(io.Close),
		module:  plugin.module,
		size:    io.SizeBytes,
	}
}

func (h *pluginHandle) ReadAt(p []byte, off int64) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if off < 0 {
		return 0, storage.ErrOutOfRange
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed || h.readAt == nil {
		return 0, fmt.Errorf("%w: plugin handle is closed", storage.ErrIOFailed)
	}
	status := h.readAt(&h.io, uint64(off), unsafe.Pointer(&p[0]), uintptr(len(p)))
	runtime.KeepAlive(p)
	if err := mapPluginStatus(status, false); err != nil {
		return 0, err
	}
	return len(p), nil
}

func (h *pluginHandle) WriteAt(p []byte, off int64) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if off < 0 {
		return 0, storage.ErrOutOfRange
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed || h.writeAt == nil {
		return 0, fmt.Errorf("%w: plugin handle is closed", storage.ErrIOFailed)
	}
	status := h.writeAt(&h.io, uint64(off), unsafe.Pointer(&p[0]), uintptr(len(p)))
	runtime.KeepAlive(p)
	if err := mapPluginStatus(status, true); err != nil {
		return 0, err
	}
	return len(p), nil
}

func (h *pluginHandle) Close() error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return nil
	}
	h.closed = true
	var flushErr error
	if h.flush != nil {
		status := h.flush(&h.io)
		if status != 0 {
			flushErr = fmt.Errorf(
				"%w: plugin flush failed: %s (%d)",
				storage.ErrIOFailed,
				statusText(status),
				status,
			)
		}
	}
	if h.closeFn != nil {
		h.closeFn(&h.io)
	}
	h.io = imgIO{}
	h.readAt = nil
	h.writeAt = nil
	h.flush = nil
	h.closeFn = nil
	h.module.release()
	h.module = nil
	return flushErr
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

func openPlugin(plugin *Plugin, path string) (*Opened, error) {
	if strings.IndexByte(path, 0) >= 0 {
		return nil, fmt.Errorf("%w: path contains NUL", ErrFileNotFound)
	}
	pathBytes := make([]byte, len(path)+1)
	copy(pathBytes, path)
	request := imgOpenRequest{
		Path:            &pathBytes[0],
		OpenFlags:       OpenFlagOpenExisting,
		SectorSize:      0,
		CreateSizeBytes: 0,
	}
	var io imgIO
	result := imgOpenResult{
		StructSize: uint32(unsafe.Sizeof(imgOpenResult{})),
		ImageState: uint32(ImageStateUnknown),
	}
	status := plugin.open(&request, &io, &result)
	runtime.KeepAlive(pathBytes)
	runtime.KeepAlive(&request)
	runtime.KeepAlive(&result)
	if status != StatusOK {
		if io.Close != 0 {
			if closeFn := newCloseFunc(io.Close); closeFn != nil {
				closeFn(&io)
			}
		}
		return nil, pluginOpenError(plugin, path, status, imageStateFromRaw(result.ImageState))
	}
	if !io.isComplete() {
		if io.Close != 0 {
			if closeFn := newCloseFunc(io.Close); closeFn != nil {
				closeFn(&io)
			}
		}
		return nil, fmt.Errorf(
			"%w: plugin %s (%s) returned an incomplete img_io for %s",
			ErrOpenFailed,
			plugin.Name,
			plugin.FileName,
			path,
		)
	}
	handle := newPluginHandle(plugin, io)
	backend := storage.NewWithHandle(handle, path, false, handle.size, false)
	return &Opened{
		Backend:        backend,
		Format:         plugin.Name,
		Extensions:     append([]string(nil), plugin.Extensions...),
		PluginFile:     plugin.FileName,
		Source:         FormatSourcePlugin,
		MmapConfigured: false,
	}, nil
}
