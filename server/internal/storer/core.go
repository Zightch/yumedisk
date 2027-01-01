package storer

import (
	"crypto/rand"
	"errors"
	"fmt"
	"strings"
	"sync"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
)

type DataChangedNotifier interface {
	NotifySessionDataChanged(sessionID uint64)
}

var ErrEmptyStorageBackend = backend.ErrEmptyStorageBackend

var generateBackendID = func(out []byte) error {
	_, err := rand.Read(out)
	return err
}

// CoreConfig is the network-side subset of Storer configuration. Disk
// selection and opening belong to backend.Prepare; Core only receives the
// prepared access and authentication claims.
type CoreConfig struct {
	ClaimCodeRW string
	ClaimCodeRO string
}

type Core struct {
	backendID [16]byte
	prepared  *backend.Prepared
	storage   *storage.Store
	exports   map[ExportID]*Export

	dataChangedMu       sync.RWMutex
	dataChangedNotifier DataChangedNotifier
	dataChangedWake     chan struct{}
	dataChangedStop     chan struct{}
	dataChangedOnce     sync.Once
	dataChangedWG       sync.WaitGroup

	closeOnce sync.Once
	closeErr  error
}

// NewCore consumes the prepared backend and starts the local exports. The
// backend must already have selected exactly one access, capacity and
// permission; NewCore never opens files, scans plugins or maps storage. On
// error the prepared backend is released before returning.
func NewCore(prepared *backend.Prepared, cfg CoreConfig) (*Core, error) {
	if prepared == nil {
		return nil, errors.New("storer core requires prepared backend")
	}
	store, err := storage.NewStore(prepared.Access)
	if err != nil {
		_ = prepared.Close()
		return nil, err
	}
	cleanup := func(err error) (*Core, error) {
		_ = store.Close()
		_ = prepared.Close()
		return nil, err
	}

	rwMaterial, err := auth.ParseClaimCode(cfg.ClaimCodeRW)
	if err != nil {
		return cleanup(fmt.Errorf("parse claim_code_rw: %w", err))
	}

	var backendID [16]byte
	if err := generateBackendID(backendID[:]); err != nil {
		return cleanup(fmt.Errorf("generate backend_id: %w", err))
	}

	exports := map[ExportID]*Export{
		ExportIDRW: newExport(ExportIDRW, rwMaterial, store, backendID),
	}

	if roMaterial, ok, err := parseROMaterial(cfg.ClaimCodeRO); err != nil {
		return cleanup(fmt.Errorf("parse claim_code_ro: %w", err))
	} else if ok {
		exports[ExportIDRO] = newExport(ExportIDRO, roMaterial, store, backendID)
	}

	core := &Core{
		backendID:       backendID,
		prepared:        prepared,
		storage:         store,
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

func parseROMaterial(claimCodeRO string) (auth.Material, bool, error) {
	if strings.TrimSpace(claimCodeRO) == "" {
		return auth.Material{}, false, nil
	}
	material, err := auth.ParseClaimCode(claimCodeRO)
	if err != nil {
		return auth.Material{}, false, err
	}
	return material, true, nil
}

func (c *Core) Close() error {
	if c == nil || (c.storage == nil && c.prepared == nil) {
		return nil
	}
	c.closeOnce.Do(func() {
		if c.dataChangedStop != nil {
			c.dataChangedOnce.Do(func() { close(c.dataChangedStop) })
		}
		c.dataChangedWG.Wait()
		var errs []error
		if c.storage != nil {
			if err := c.storage.Close(); err != nil {
				errs = append(errs, err)
			}
		}
		if c.prepared != nil {
			if err := c.prepared.Close(); err != nil {
				errs = append(errs, err)
			}
		}
		c.closeErr = errors.Join(errs...)
	})
	return c.closeErr
}

func (c *Core) StoragePath() string {
	if c == nil || c.prepared == nil {
		return ""
	}
	return c.prepared.Path
}

func (c *Core) BackendID() [16]byte {
	if c == nil {
		return [16]byte{}
	}
	return c.backendID
}

func (c *Core) SetDataChangedNotifier(notifier DataChangedNotifier) {
	if c == nil {
		return
	}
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
		case <-c.dataChangedStop:
			return
		default:
		}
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
