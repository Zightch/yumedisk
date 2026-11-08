package storer

import (
	"yumedisk/server/internal/config"
	filestorage "yumedisk/server/internal/storage/file"
)

type sharedStorage struct {
	backend *filestorage.Backend
}

func openSharedStorage(cfg config.StorerConfig) (*sharedStorage, error) {
	var (
		backend *filestorage.Backend
		err     error
	)
	if cfg.RamSizeMB > 0 {
		size, sizeErr := cfg.RamSizeBytes()
		if sizeErr != nil {
			return nil, sizeErr
		}
		backend, err = filestorage.NewMemory(size)
	} else {
		backend, err = filestorage.Open(cfg.StorageFilePath, false)
	}
	if err != nil {
		return nil, err
	}
	return &sharedStorage{backend: backend}, nil
}

func (s *sharedStorage) Close() error {
	if s == nil || s.backend == nil {
		return nil
	}
	return s.backend.Close()
}

func (s *sharedStorage) Path() string {
	return s.backend.Path()
}

func (s *sharedStorage) Size() uint64 {
	return s.backend.Size()
}
