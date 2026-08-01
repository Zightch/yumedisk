package filestorage

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"
)

var (
	ErrReadOnly   = errors.New("storage backend is read only")
	ErrOutOfRange = errors.New("storage access out of range")
	ErrIOFailed   = errors.New("storage io failed")
)

type Backend struct {
	mu       sync.RWMutex
	file     fileHandle
	path     string
	readOnly bool
	size     uint64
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

func Open(path string, readOnly bool) (*Backend, error) {
	if !readOnly {
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return nil, fmt.Errorf("create storage directory: %w", err)
		}
	}

	flags := os.O_RDONLY
	if !readOnly {
		flags = os.O_CREATE | os.O_RDWR
	}

	file, err := os.OpenFile(path, flags, 0o644)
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

	return &Backend{
		file:     file,
		path:     path,
		readOnly: readOnly,
		size:     uint64(info.Size()),
	}, nil
}

func (b *Backend) Close() error {
	b.mu.Lock()
	defer b.mu.Unlock()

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

	if err := b.lockReadContext(ctx); err != nil {
		return err
	}
	defer b.mu.RUnlock()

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

	if err := b.lockWriteContext(ctx); err != nil {
		return err
	}
	defer b.mu.Unlock()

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

func (b *Backend) lockReadContext(ctx context.Context) error {
	for !b.mu.TryRLock() {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(time.Millisecond):
		}
	}
	return nil
}

func (b *Backend) lockWriteContext(ctx context.Context) error {
	for !b.mu.TryLock() {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(time.Millisecond):
		}
	}
	return nil
}
