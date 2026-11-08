package filestorage

import (
	"errors"
	"fmt"
	"io"
)

const bytesPerMB = uint64(1024 * 1024)

// NewMemory 创建一个零初始化的内存盘后端。数据不落盘，进程退出即丢弃。
func NewMemory(size uint64) (*Backend, error) {
	if size == 0 {
		return nil, errors.New("memory storage size must be non-zero")
	}
	maxInt := uint64(^uint(0) >> 1)
	if size > maxInt {
		return nil, errors.New("memory storage size exceeds address space")
	}
	return &Backend{
		file: &memoryFile{data: make([]byte, int(size))},
		path: fmt.Sprintf("ram:%dMB", size/bytesPerMB),
		size: size,
	}, nil
}

type memoryFile struct {
	data []byte
}

func (m *memoryFile) ReadAt(p []byte, offset int64) (int, error) {
	if offset < 0 || offset > int64(len(m.data)) {
		return 0, io.EOF
	}
	n := copy(p, m.data[offset:])
	if n < len(p) {
		return n, io.EOF
	}
	return n, nil
}

func (m *memoryFile) WriteAt(p []byte, offset int64) (int, error) {
	if offset < 0 || offset > int64(len(m.data)) {
		return 0, io.ErrShortWrite
	}
	n := copy(m.data[offset:], p)
	if n < len(p) {
		return n, io.ErrShortWrite
	}
	return n, nil
}

func (m *memoryFile) Close() error {
	return nil
}
