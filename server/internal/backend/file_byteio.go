package backend

import (
	"fmt"
	"os"
	"sync"

	"yumedisk/byteio"
)

type fileByteIO struct {
	mu       sync.RWMutex
	file     *os.File
	size     uint64
	readOnly bool
}

var _ byteio.ByteIO = (*fileByteIO)(nil)

func newFileByteIO(file *os.File, size uint64, readOnly bool) *fileByteIO {
	return &fileByteIO{file: file, size: size, readOnly: readOnly}
}

func byteIOError(status byteio.Status, cause error) error {
	if cause == nil {
		return &byteio.Error{Status: status}
	}
	return fmt.Errorf("%w: %w", &byteio.Error{Status: status}, cause)
}

func (f *fileByteIO) SizeBytes() uint64 { return f.size }

func (f *fileByteIO) validateRange(offset, length uint64) error {
	if offset > f.size || length > f.size-offset {
		return &byteio.Error{Status: byteio.StatusOutOfRange}
	}
	return nil
}

func (f *fileByteIO) ReadAt(offset uint64, buffer []byte) error {
	if err := f.validateRange(offset, uint64(len(buffer))); err != nil {
		return err
	}
	if len(buffer) == 0 {
		return nil
	}
	f.mu.RLock()
	defer f.mu.RUnlock()
	n, err := f.file.ReadAt(buffer, int64(offset))
	if err != nil || n != len(buffer) {
		if err == nil {
			err = fmt.Errorf("short read: got %d want %d", n, len(buffer))
		}
		return byteIOError(byteio.StatusIOError, err)
	}
	return nil
}

func (f *fileByteIO) WriteAt(offset uint64, data []byte) error {
	if err := f.validateRange(offset, uint64(len(data))); err != nil {
		return err
	}
	if len(data) == 0 {
		return nil
	}
	if f.readOnly {
		return &byteio.Error{Status: byteio.StatusReadOnly}
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.writeChunk(offset, data)
}

func (f *fileByteIO) writeChunk(offset uint64, data []byte) error {
	n, err := f.file.WriteAt(data, int64(offset))
	if err != nil || n != len(data) {
		if err == nil {
			err = fmt.Errorf("short write: got %d want %d", n, len(data))
		}
		return byteIOError(byteio.StatusIOError, err)
	}
	return nil
}

func (f *fileByteIO) FillRange(offset, length uint64, value byte) error {
	if err := f.validateRange(offset, length); err != nil {
		return err
	}
	if length == 0 {
		return nil
	}
	if f.readOnly {
		return &byteio.Error{Status: byteio.StatusReadOnly}
	}
	buffer := make([]byte, min(length, 64*1024))
	for index := range buffer {
		buffer[index] = value
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	for length > 0 {
		step := min(length, uint64(len(buffer)))
		if err := f.writeChunk(offset, buffer[:step]); err != nil {
			return err
		}
		offset += step
		length -= step
	}
	return nil
}

func (f *fileByteIO) Flush() error {
	if f.readOnly {
		return nil
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	if err := syncFile(f.file); err != nil {
		return byteIOError(byteio.StatusIOError, err)
	}
	return nil
}
