//go:build !linux && !windows

package backend

import "os"

type mappingHandle struct{}

func openMappedFile(*os.File, uint64, bool) ([]byte, mappingHandle, error) {
	return nil, mappingHandle{}, errMmapUnsupported
}

func syncMappedRegion([]byte, mappingHandle) error { return nil }

func closeMappedRegion([]byte, mappingHandle) error { return nil }
