package storage

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
)

var (
	ErrReadOnly   = errors.New("storage backend is read only")
	ErrOutOfRange = errors.New("storage access out of range")
	ErrIOFailed   = errors.New("storage io failed")
)

type Backend struct {
	gate     ioGate
	file     fileHandle
	path     string
	readOnly bool
	mmap     bool
	size     uint64
}

// Handle is the minimal read/write/close capability a storage backend needs.
// Plugin backends implement it to reuse ioGate, range checks and context checks.
type Handle interface {
	ReadAt(p []byte, off int64) (n int, err error)
	WriteAt(p []byte, off int64) (n int, err error)
	Close() error
}

type fileHandle interface {
	ReadAt(p []byte, off int64) (n int, err error)
	WriteAt(p []byte, off int64) (n int, err error)
	Close() error
}

// contextReader and contextWriter are optional capabilities. Ordinary
// os.File handles use the non-cancellable fallback; storage backends that can
// interrupt their underlying operation may implement either capability.
type contextReader interface {
	ReadAtContext(ctx context.Context, p []byte, off int64) (n int, err error)
}

type contextWriter interface {
	WriteAtContext(ctx context.Context, p []byte, off int64) (n int, err error)
}

// NewWithHandle wraps an already-opened handle in a storage Backend. It reuses
// the same ioGate, range checks and context checks as file and memory backends.
func NewWithHandle(handle Handle, path string, readOnly bool, size uint64, mmapActive bool) *Backend {
	return &Backend{
		file:     handle,
		path:     path,
		readOnly: readOnly,
		mmap:     mmapActive,
		size:     size,
	}
}

// Open opens an existing file only. It never creates the file or its parent
// directory; a missing file or directory fails the startup path.
func Open(path string, readOnly bool, mmapEnabled bool) (*Backend, error) {
	flags := os.O_RDONLY
	if !readOnly {
		flags = os.O_RDWR
	}

	file, err := os.OpenFile(path, flags, 0)
	if err != nil {
		if readOnly {
			return nil, fmt.Errorf("open read-only storage file: %w", err)
		}
		return nil, fmt.Errorf("open storage file: %w", err)
	}

	info, err := file.Stat()
	if err != nil {
		_ = file.Close()
		return nil, fmt.Errorf("stat storage file: %w", err)
	}

	size := uint64(info.Size())
	var handle fileHandle = file
	mmapActive := false
	if mmapEnabled && size > 0 {
		if mapped, mapErr := openMappedFile(file, size, readOnly); mapErr == nil {
			handle = mapped
			mmapActive = true
		}
	}
	return &Backend{
		file:     handle,
		path:     path,
		readOnly: readOnly,
		mmap:     mmapActive,
		size:     size,
	}, nil
}

func (b *Backend) Close() error {
	_ = b.gate.acquire(context.Background(), true)
	defer b.gate.release(true)

	if b.file == nil {
		return nil
	}

	err := b.file.Close()
	b.file = nil
	return err
}

func (b *Backend) Path() string {
	return b.path
}

func (b *Backend) ReadOnly() bool {
	return b.readOnly
}

func (b *Backend) Size() uint64 {
	return b.size
}

// MmapActive reports whether this backend is backed by an active file mapping.
func (b *Backend) MmapActive() bool {
	return b.mmap
}

func (b *Backend) ReadAt(offset uint64, dst []byte) error {
	return b.ReadAtContext(context.Background(), offset, dst)
}

func (b *Backend) ReadAtContext(ctx context.Context, offset uint64, dst []byte) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if len(dst) == 0 {
		return nil
	}
	if err := b.checkRange(offset, uint64(len(dst))); err != nil {
		return err
	}

	if err := b.gate.acquire(ctx, false); err != nil {
		return err
	}
	defer b.gate.release(false)

	if b.file == nil {
		return ErrIOFailed
	}

	reader, contextAware := b.file.(contextReader)
	var n int
	var err error
	if contextAware {
		n, err = reader.ReadAtContext(ctx, dst, int64(offset))
	} else {
		n, err = b.file.ReadAt(dst, int64(offset))
	}
	if err != nil && (errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded)) {
		return err
	}
	if err != nil && !errors.Is(err, io.EOF) {
		return fmt.Errorf("read raw storage: %w", err)
	}
	if n != len(dst) {
		return ErrIOFailed
	}
	return nil
}

func (b *Backend) WriteAt(offset uint64, src []byte) error {
	return b.WriteAtContext(context.Background(), offset, src)
}

func (b *Backend) WriteAtContext(ctx context.Context, offset uint64, src []byte) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if len(src) == 0 {
		return nil
	}
	if b.readOnly {
		return ErrReadOnly
	}
	if err := b.checkRange(offset, uint64(len(src))); err != nil {
		return err
	}

	if err := b.gate.acquire(ctx, true); err != nil {
		return err
	}
	defer b.gate.release(true)

	if b.file == nil {
		return ErrIOFailed
	}

	writer, contextAware := b.file.(contextWriter)
	var n int
	var err error
	if contextAware {
		n, err = writer.WriteAtContext(ctx, src, int64(offset))
	} else {
		n, err = b.file.WriteAt(src, int64(offset))
	}
	// A context-aware backend may report cancellation after committing the
	// complete write. Treat that as committed; Service will run its commit hook
	// and return the context error afterwards.
	if n == len(src) && (errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded)) {
		err = nil
	}
	if err != nil {
		if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
			return err
		}
		return fmt.Errorf("write raw storage: %w", err)
	}
	if n != len(src) {
		return ErrIOFailed
	}
	return nil
}

func (b *Backend) checkRange(offset, length uint64) error {
	if length == 0 {
		return nil
	}
	if offset > b.size {
		return ErrOutOfRange
	}
	if length > b.size-offset {
		return ErrOutOfRange
	}
	return nil
}
