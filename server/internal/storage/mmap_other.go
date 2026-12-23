//go:build !linux && !windows

package storage

import "os"

type mappingHandle struct{}

func openMappedFile(*os.File, uint64, bool) (fileHandle, error) {
	return nil, errMmapUnsupported
}

func unmapRegion([]byte, mappingHandle) error {
	return nil
}
