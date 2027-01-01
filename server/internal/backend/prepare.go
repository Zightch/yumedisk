// Package backend prepares a disk from configuration and hands one selected
// access capability to the network side. It never opens listeners, registers
// routes, creates sessions, or starts network workers.
package backend

import (
	"errors"
	"fmt"
	"log"
	"os"
	"strings"
	"sync"

	"yumedisk/server/internal/config"
	"yumedisk/server/internal/imgplugin"
	"yumedisk/server/internal/storage"
)

const bytesPerMB = uint64(1024 * 1024)

const SourceRAM imgplugin.FormatSource = "ram"

var (
	ErrEmptyStorageBackend = errors.New("storage backend size must be non-zero")
	errMmapUnsupported     = errors.New("storage mmap unsupported")
)

// Options carries non-configuration caller choices. The Storer config itself
// has no read-only storage switch; tests and internal callers can request a
// read-only backend or a fixed plugin directory through this boundary.
type Options struct {
	ReadOnly  bool
	PluginDir string
}

// Info records what the backend actually selected for logs and diagnostics.
type Info struct {
	Format         string
	Source         imgplugin.FormatSource
	Path           string
	PluginFile     string
	MmapConfigured bool
	MmapActive     bool
}

// Prepared owns the selected Access and every underlying resource needed to
// keep it valid: mapped file, ordinary file, or plugin instance and module.
// Close is the sole release path and syncs before releasing resources.
type Prepared struct {
	Access storage.Access
	Info

	syncFn    func() error
	closeFn   func() error
	closeOnce sync.Once
	closeErr  error
}

// NewPrepared validates an already-selected Access and wraps it with explicit
// sync and release callbacks. It is also the injection boundary for tests and
// other components that already own a ByteIO or memory region.
func NewPrepared(access storage.Access, info Info, syncFn, closeFn func() error) (*Prepared, error) {
	if access.Size == 0 {
		return nil, fmt.Errorf("%w: %s", ErrEmptyStorageBackend, info.Path)
	}
	if err := storage.ValidateAccess(access); err != nil {
		return nil, err
	}
	return &Prepared{
		Access:  access,
		Info:    info,
		syncFn:  syncFn,
		closeFn: closeFn,
	}, nil
}

func (p *Prepared) SizeBytes() uint64 {
	if p == nil {
		return 0
	}
	return p.Access.Size
}

func (p *Prepared) ReadOnly() bool {
	if p == nil {
		return false
	}
	return p.Access.ReadOnly
}

func (p *Prepared) Sync() error {
	if p == nil || p.syncFn == nil {
		return nil
	}
	return p.syncFn()
}

// Close syncs and releases resources exactly once. A sync failure does not
// skip unmap/close/module release; both failures are returned together.
func (p *Prepared) Close() error {
	if p == nil {
		return nil
	}
	p.closeOnce.Do(func() {
		var errs []error
		if err := p.Sync(); err != nil {
			errs = append(errs, fmt.Errorf("sync storage: %w", err))
		}
		if p.closeFn != nil {
			if err := p.closeFn(); err != nil {
				errs = append(errs, fmt.Errorf("close storage: %w", err))
			}
		}
		p.closeErr = errors.Join(errs...)
	})
	return p.closeErr
}

// Prepare uses the executable directory for plugin discovery.
func Prepare(cfg config.StorerConfig) (*Prepared, error) {
	return PrepareWithOptions(cfg, Options{})
}

// PrepareWithOptions prepares RAM, builtin RAW (mmap or ordinary file ByteIO),
// or a plugin format. It rejects configuration conflicts, invalid capacities,
// missing files, empty disks, unknown formats, and unsupported plugin use
// before the network side exists.
func PrepareWithOptions(cfg config.StorerConfig, opts Options) (*Prepared, error) {
	hasFile := strings.TrimSpace(cfg.StorageFilePath) != ""
	hasRAM := cfg.RamSizeMB > 0
	if hasFile == hasRAM {
		return nil, errors.New("exactly one of storage_file_path or ram_size must be configured")
	}
	if hasRAM {
		size, err := cfg.RamSizeBytes()
		if err != nil {
			return nil, err
		}
		region, err := allocateZeroed(size)
		if err != nil {
			return nil, err
		}
		path := fmt.Sprintf("ram:%dMB", size/bytesPerMB)
		prepared, err := NewPrepared(
			storage.NewMemoryAccess(region, opts.ReadOnly),
			Info{
				Format:         "ram",
				Source:         SourceRAM,
				Path:           path,
				MmapConfigured: cfg.StorageMmap,
				MmapActive:     false,
			},
			nil,
			nil,
		)
		if err != nil {
			return nil, err
		}
		logSelection(prepared)
		return prepared, nil
	}

	format, auto, err := cfg.StorageFileFormatSelection()
	if err != nil {
		return nil, err
	}
	var opened *imgplugin.Opened
	if opts.PluginDir != "" {
		opened, err = imgplugin.OpenFileFromDir(
			opts.PluginDir,
			cfg.StorageFilePath,
			format,
			auto,
			opts.ReadOnly,
		)
	} else {
		opened, err = imgplugin.OpenFile(
			cfg.StorageFilePath,
			format,
			auto,
			opts.ReadOnly,
		)
	}
	if err != nil {
		return nil, err
	}
	if opened.Source == imgplugin.FormatSourceBuiltin {
		return prepareRawFile(cfg, opts)
	}
	return preparePlugin(cfg, opts, opened)
}

func prepareRawFile(cfg config.StorerConfig, opts Options) (*Prepared, error) {
	flags := os.O_RDWR
	if opts.ReadOnly {
		flags = os.O_RDONLY
	}
	file, err := openFile(cfg.StorageFilePath, flags, 0)
	if err != nil {
		if opts.ReadOnly {
			return nil, fmt.Errorf("open read-only storage file: %w", err)
		}
		return nil, fmt.Errorf("open storage file: %w", err)
	}
	closeOnFailure := true
	defer func() {
		if closeOnFailure {
			_ = file.Close()
		}
	}()

	info, err := file.Stat()
	if err != nil {
		return nil, fmt.Errorf("stat storage file: %w", err)
	}
	size := uint64(info.Size())
	if size == 0 {
		return nil, fmt.Errorf("%w: %s", ErrEmptyStorageBackend, cfg.StorageFilePath)
	}

	if cfg.StorageMmap {
		region, handle, mapErr := openMapping(file, size, opts.ReadOnly)
		if mapErr == nil && region != nil {
			resource := &mappedResource{
				file:     file,
				region:   region,
				handle:   handle,
				readOnly: opts.ReadOnly,
			}
			prepared, prepareErr := NewPrepared(
				storage.NewMemoryAccess(region, opts.ReadOnly),
				Info{
					Format:         imgplugin.BuiltinRawFormat,
					Source:         imgplugin.FormatSourceBuiltin,
					Path:           cfg.StorageFilePath,
					MmapConfigured: true,
					MmapActive:     true,
				},
				resource.sync,
				resource.close,
			)
			if prepareErr != nil {
				_ = resource.close()
				return nil, prepareErr
			}
			closeOnFailure = false
			logSelection(prepared)
			return prepared, nil
		}
		if mapErr == nil {
			mapErr = errMmapUnsupported
		}
		log.Printf(
			"storage mmap fallback: format=%s path=%s error=%v",
			imgplugin.BuiltinRawFormat,
			cfg.StorageFilePath,
			mapErr,
		)
	}

	fileIO := newFileByteIO(file, size, opts.ReadOnly)
	prepared, prepareErr := NewPrepared(
		storage.NewByteIOAccess(fileIO, opts.ReadOnly),
		Info{
			Format:         imgplugin.BuiltinRawFormat,
			Source:         imgplugin.FormatSourceBuiltin,
			Path:           cfg.StorageFilePath,
			MmapConfigured: cfg.StorageMmap,
			MmapActive:     false,
		},
		fileIO.Flush,
		func() error { return closeFile(file) },
	)
	if prepareErr != nil {
		return nil, prepareErr
	}
	closeOnFailure = false
	logSelection(prepared)
	return prepared, nil
}

func preparePlugin(cfg config.StorerConfig, opts Options, opened *imgplugin.Opened) (*Prepared, error) {
	if opened == nil || opened.Instance == nil {
		return nil, fmt.Errorf("plugin format did not provide an instance")
	}
	instance := opened.Instance
	fail := func(err error) (*Prepared, error) {
		_ = instance.ByteIO().Flush()
		_ = instance.Close()
		return nil, err
	}
	ioView := instance.ByteIO()
	access := storage.NewByteIOAccess(ioView, opts.ReadOnly)
	prepared, err := NewPrepared(
		access,
		Info{
			Format:         opened.Format,
			Source:         opened.Source,
			Path:           cfg.StorageFilePath,
			PluginFile:     opened.PluginFile,
			MmapConfigured: cfg.StorageMmap,
			MmapActive:     false,
		},
		ioView.Flush,
		instance.Close,
	)
	if err != nil {
		return fail(err)
	}
	logSelection(prepared)
	return prepared, nil
}

func logSelection(prepared *Prepared) {
	access := "byteio"
	if prepared.Access.Region != nil {
		access = "memory-region"
	}
	log.Printf(
		"storage backend: format=%s path=%s access=%s source=%s plugin=%s size_bytes=%d read_only=%t mmap_configured=%t mmap_actual=%t",
		prepared.Format,
		prepared.Path,
		access,
		prepared.Source,
		prepared.PluginFile,
		prepared.SizeBytes(),
		prepared.ReadOnly(),
		prepared.MmapConfigured,
		prepared.MmapActive,
	)
}
