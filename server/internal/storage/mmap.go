package storage

import (
	"errors"
	"os"
)

var errMmapUnsupported = errors.New("storage mmap unsupported")

const maxInt = int(^uint(0) >> 1)

// mappedFile 把整文件共享映射适配成 fileHandle，读写是一次内存拷贝。
type mappedFile struct {
	file     *os.File
	region   []byte
	platform mappingHandle
}

func (m *mappedFile) ReadAt(p []byte, off int64) (int, error) {
	copy(p, m.region[off:])
	return len(p), nil
}

func (m *mappedFile) WriteAt(p []byte, off int64) (int, error) {
	copy(m.region[off:], p)
	return len(p), nil
}

func (m *mappedFile) Close() error {
	var unmapErr error
	if m.region != nil {
		unmapErr = unmapRegion(m.region, m.platform)
		m.region = nil
	}
	closeErr := m.file.Close()
	if unmapErr != nil {
		return unmapErr
	}
	return closeErr
}
