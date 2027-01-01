package backend

import (
	"errors"
	"fmt"
	"os"
)

const maxInt = int(^uint(0) >> 1)

var (
	maxMemoryBytes = uint64(^uint(0) >> 1)
	openFile       = os.OpenFile
	openMapping    = openMappedFile
	syncMapping    = syncMappedRegion
	closeMapping   = closeMappedRegion
	syncFile       = func(file *os.File) error { return file.Sync() }
	closeFile      = func(file *os.File) error { return file.Close() }
)

func allocateZeroed(size uint64) (region []byte, err error) {
	if size == 0 {
		return nil, errors.New("memory storage size must be non-zero")
	}
	if size > maxMemoryBytes {
		return nil, errors.New("memory storage size exceeds address space")
	}
	defer func() {
		if recovered := recover(); recovered != nil {
			region = nil
			err = fmt.Errorf("allocate memory storage: %v", recovered)
		}
	}()
	region = make([]byte, int(size))
	return region, nil
}

type mappedResource struct {
	file     *os.File
	region   []byte
	handle   mappingHandle
	readOnly bool
}

func (m *mappedResource) sync() error {
	if m.readOnly {
		return nil
	}
	var errs []error
	if err := syncMapping(m.region, m.handle); err != nil {
		errs = append(errs, fmt.Errorf("sync mapped region: %w", err))
	}
	if err := syncFile(m.file); err != nil {
		errs = append(errs, fmt.Errorf("sync mapped file: %w", err))
	}
	return errors.Join(errs...)
}

func (m *mappedResource) close() error {
	var errs []error
	if m.region != nil {
		if err := closeMapping(m.region, m.handle); err != nil {
			errs = append(errs, fmt.Errorf("unmap region: %w", err))
		}
		m.region = nil
	}
	if m.file != nil {
		if err := closeFile(m.file); err != nil {
			errs = append(errs, fmt.Errorf("close mapped file: %w", err))
		}
		m.file = nil
	}
	return errors.Join(errs...)
}
