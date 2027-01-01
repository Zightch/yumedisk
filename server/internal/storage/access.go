package storage

import (
	"context"
	"errors"
	"fmt"

	"yumedisk/byteio"
)

var (
	ErrReadOnly      = errors.New("storage backend is read only")
	ErrOutOfRange    = errors.New("storage access out of range")
	ErrIOFailed      = errors.New("storage io failed")
	ErrInvalidAccess = errors.New("invalid storage access")
)

// Access describes the single access capability selected for a disk. Exactly
// one of Region (a bounded in-process memory region) and IO (a standard ByteIO)
// is set. Size and ReadOnly carry the capacity and the backend permission.
type Access struct {
	Region   []byte
	IO       byteio.ByteIO
	Size     uint64
	ReadOnly bool
}

func NewMemoryAccess(region []byte, readOnly bool) Access {
	return Access{
		Region:   region,
		Size:     uint64(len(region)),
		ReadOnly: readOnly,
	}
}

func NewByteIOAccess(io byteio.ByteIO, readOnly bool) Access {
	var size uint64
	if io != nil {
		size = io.SizeBytes()
	}
	return Access{
		IO:       io,
		Size:     size,
		ReadOnly: readOnly,
	}
}

// ValidateAccess enforces the handoff boundary: exactly one access source,
// matching capacity and a non-zero logical size.
func ValidateAccess(access Access) error {
	hasMemory := access.Region != nil
	hasByteIO := access.IO != nil
	if hasMemory && hasByteIO {
		return fmt.Errorf("%w: both memory region and byteio were provided", ErrInvalidAccess)
	}
	if !hasMemory && !hasByteIO {
		return fmt.Errorf("%w: neither memory region nor byteio was provided", ErrInvalidAccess)
	}
	if access.Size == 0 {
		return fmt.Errorf("%w: size must be non-zero", ErrInvalidAccess)
	}
	if hasMemory {
		if access.Size != uint64(len(access.Region)) {
			return fmt.Errorf(
				"%w: memory region length %d does not match size %d",
				ErrInvalidAccess,
				len(access.Region),
				access.Size,
			)
		}
		return nil
	}
	if providerSize := access.IO.SizeBytes(); access.Size != providerSize {
		return fmt.Errorf(
			"%w: byteio size %d does not match size %d",
			ErrInvalidAccess,
			providerSize,
			access.Size,
		)
	}
	return nil
}

// Store owns the concurrency gate and the unified request checks over one
// selected Access. Resource lifetime stays with the backend that produced the
// Access: callers drain and close the Store before releasing that backend.
type Store struct {
	gate   ioGate
	access Access
	closed bool
}

func NewStore(access Access) (*Store, error) {
	if err := ValidateAccess(access); err != nil {
		return nil, err
	}
	if access.Region != nil {
		access.Region = access.Region[:len(access.Region):len(access.Region)]
	}
	return &Store{access: access}, nil
}

func (s *Store) Size() uint64 {
	if s == nil {
		return 0
	}
	return s.access.Size
}

func (s *Store) ReadOnly() bool {
	if s == nil {
		return false
	}
	return s.access.ReadOnly
}

func (s *Store) checkRange(offset, length uint64) error {
	if offset > s.access.Size || length > s.access.Size-offset {
		return ErrOutOfRange
	}
	return nil
}

func mapByteIOError(err error) error {
	if err == nil {
		return nil
	}
	if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return err
	}
	status := byteio.StatusOf(err)
	switch status {
	case byteio.StatusInvalidArgument, byteio.StatusOutOfRange:
		return fmt.Errorf("%w: %v", ErrOutOfRange, err)
	case byteio.StatusReadOnly:
		return fmt.Errorf("%w: %v", ErrReadOnly, err)
	default:
		return fmt.Errorf("%w: %v", ErrIOFailed, err)
	}
}

func (s *Store) ReadAt(offset uint64, dst []byte) error {
	return s.ReadAtContext(context.Background(), offset, dst)
}

func (s *Store) ReadAtContext(ctx context.Context, offset uint64, dst []byte) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if err := s.checkRange(offset, uint64(len(dst))); err != nil {
		return err
	}
	if len(dst) == 0 {
		return nil
	}
	if err := s.gate.acquire(ctx, false); err != nil {
		return err
	}
	defer s.gate.release(false)
	if s.closed {
		return ErrIOFailed
	}
	if s.access.Region != nil {
		start := int(offset)
		copy(dst, s.access.Region[start:start+len(dst)])
		return nil
	}
	return mapByteIOError(s.access.IO.ReadAt(offset, dst))
}

func (s *Store) WriteAt(offset uint64, src []byte) error {
	return s.WriteAtContext(context.Background(), offset, src)
}

func (s *Store) WriteAtContext(ctx context.Context, offset uint64, src []byte) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if err := s.checkRange(offset, uint64(len(src))); err != nil {
		return err
	}
	if len(src) == 0 {
		return nil
	}
	if s.access.ReadOnly {
		return ErrReadOnly
	}
	if err := s.gate.acquire(ctx, true); err != nil {
		return err
	}
	defer s.gate.release(true)
	if s.closed {
		return ErrIOFailed
	}
	if s.access.Region != nil {
		start := int(offset)
		copy(s.access.Region[start:start+len(src)], src)
		return nil
	}
	return mapByteIOError(s.access.IO.WriteAt(offset, src))
}

func (s *Store) FillRange(offset, length uint64, value byte) error {
	return s.FillRangeContext(context.Background(), offset, length, value)
}

func (s *Store) FillRangeContext(ctx context.Context, offset, length uint64, value byte) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if err := s.checkRange(offset, length); err != nil {
		return err
	}
	if length == 0 {
		return nil
	}
	if s.access.ReadOnly {
		return ErrReadOnly
	}
	if err := s.gate.acquire(ctx, true); err != nil {
		return err
	}
	defer s.gate.release(true)
	if s.closed {
		return ErrIOFailed
	}
	if s.access.Region != nil {
		start := int(offset)
		end := start + int(length)
		for index := start; index < end; index++ {
			s.access.Region[index] = value
		}
		return nil
	}
	return mapByteIOError(s.access.IO.FillRange(offset, length, value))
}

func (s *Store) Flush() error {
	return s.FlushContext(context.Background())
}

func (s *Store) FlushContext(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if err := s.gate.acquire(ctx, true); err != nil {
		return err
	}
	defer s.gate.release(true)
	if s.closed {
		return ErrIOFailed
	}
	if s.access.IO == nil {
		return nil
	}
	return mapByteIOError(s.access.IO.Flush())
}

func (s *Store) Close() error {
	if s == nil {
		return nil
	}
	if err := s.gate.acquire(context.Background(), true); err != nil {
		return err
	}
	defer s.gate.release(true)
	s.closed = true
	return nil
}
