package storer

import (
	"crypto/rand"
	"errors"
	"fmt"
	"log"
	"sync"

	"yumedisk/server/internal/config"
	"yumedisk/server/internal/imgplugin"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
)

type DataChangedNotifier interface {
	NotifySessionDataChanged(sessionID uint64)
}

var ErrEmptyStorageBackend = errors.New("storage backend size must be non-zero")

type Core struct {
	backendID [16]byte
	storage   *storage.Backend
	exports   map[ExportID]*Export

	dataChangedMu       sync.RWMutex
	dataChangedNotifier DataChangedNotifier
	dataChangedWake     chan struct{}
	dataChangedStop     chan struct{}
	dataChangedOnce     sync.Once
	dataChangedWG       sync.WaitGroup
}

func NewCore(cfg config.StorerConfig) (*Core, error) {
	storage, err := openStorage(cfg)
	if err != nil {
		return nil, err
	}
	if storage.Size() == 0 {
		_ = storage.Close()
		return nil, fmt.Errorf("%w: %s", ErrEmptyStorageBackend, storage.Path())
	}

	rwMaterial, err := cfg.ClaimMaterialRW()
	if err != nil {
		_ = storage.Close()
		return nil, fmt.Errorf("parse claim_code_rw: %w", err)
	}

	var backendID [16]byte
	if _, err := rand.Read(backendID[:]); err != nil {
		_ = storage.Close()
		return nil, fmt.Errorf("generate backend_id: %w", err)
	}

	exports := map[ExportID]*Export{
		ExportIDRW: newExport(ExportIDRW, rwMaterial, storage, backendID),
	}

	if roMaterial, ok, err := cfg.ClaimMaterialRO(); err != nil {
		_ = storage.Close()
		return nil, fmt.Errorf("parse claim_code_ro: %w", err)
	} else if ok {
		exports[ExportIDRO] = newExport(ExportIDRO, roMaterial, storage, backendID)
	}

	core := &Core{
		backendID:       backendID,
		storage:         storage,
		exports:         exports,
		dataChangedWake: make(chan struct{}, 1),
		dataChangedStop: make(chan struct{}),
	}
	if _, ok := exports[ExportIDRO]; ok {
		core.dataChangedWG.Add(1)
		go core.runDataChangedWorker()
		exports[ExportIDRW].SessionService().SetWriteCommittedHook(func(session.Record) {
			core.handleRWWriteCommitted()
		})
	}
	return core, nil
}

func (c *Core) Close() error {
	if c == nil || c.storage == nil {
		return nil
	}
	c.dataChangedOnce.Do(func() { close(c.dataChangedStop) })
	c.dataChangedWG.Wait()
	return c.storage.Close()
}

func (c *Core) StoragePath() string {
	return c.storage.Path()
}

func (c *Core) BackendID() [16]byte {
	return c.backendID
}

func (c *Core) SetDataChangedNotifier(notifier DataChangedNotifier) {
	c.dataChangedMu.Lock()
	c.dataChangedNotifier = notifier
	c.dataChangedMu.Unlock()
}

func (c *Core) ExportIDs() []ExportID {
	ids := []ExportID{ExportIDRW}
	if _, ok := c.exports[ExportIDRO]; ok {
		ids = append(ids, ExportIDRO)
	}
	return ids
}

func (c *Core) Export(id ExportID) (*Export, bool) {
	export, ok := c.exports[id]
	return export, ok
}

func (c *Core) handleRWWriteCommitted() {
	select {
	case c.dataChangedWake <- struct{}{}:
	default:
	}
}

func (c *Core) runDataChangedWorker() {
	defer c.dataChangedWG.Done()
	for {
		select {
		case <-c.dataChangedWake:
			c.emitDataChanged()
		case <-c.dataChangedStop:
			return
		}
	}
}

func (c *Core) emitDataChanged() {
	roExport, ok := c.exports[ExportIDRO]
	if !ok {
		return
	}

	c.dataChangedMu.RLock()
	notifier := c.dataChangedNotifier
	c.dataChangedMu.RUnlock()
	if notifier == nil {
		return
	}

	for _, sessionID := range roExport.SessionService().LiveSessionIDs() {
		notifier.NotifySessionDataChanged(sessionID)
	}
}

func openStorage(cfg config.StorerConfig) (*storage.Backend, error) {
	if cfg.RamSizeMB == 0 {
		format, auto, err := cfg.StorageFileFormatSelection()
		if err != nil {
			return nil, err
		}
		opened, err := imgplugin.OpenFile(
			cfg.StorageFilePath,
			format,
			auto,
			false,
			cfg.StorageMmap,
		)
		if err != nil {
			return nil, err
		}
		backend := opened.Backend
		log.Printf(
			"storage format=%s mmap configured=%t actual=%t path=%s",
			opened.Format,
			cfg.StorageMmap,
			backend.MmapActive(),
			backend.Path(),
		)
		return backend, nil
	}
	size, err := cfg.RamSizeBytes()
	if err != nil {
		return nil, err
	}
	return storage.NewMemory(size)
}
