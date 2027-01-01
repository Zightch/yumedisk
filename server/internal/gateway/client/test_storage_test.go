package client

import (
	"testing"

	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/storage"
)

func newRawStore(t *testing.T, path string, readOnly bool) *storage.Store {
	t.Helper()
	prepared, err := backend.PrepareWithOptions(config.StorerConfig{
		StorageFilePath: path,
		StorageMmap:     true,
	}, backend.Options{ReadOnly: readOnly})
	if err != nil {
		t.Fatalf("prepare storage: %v", err)
	}
	store, err := storage.NewStore(prepared.Access)
	if err != nil {
		_ = prepared.Close()
		t.Fatalf("new storage store: %v", err)
	}
	t.Cleanup(func() {
		_ = store.Close()
		_ = prepared.Close()
	})
	return store
}
