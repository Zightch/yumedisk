package storer

import (
	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/route"
	"yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
	gatewaylink "yumedisk/server/internal/storer/gateway/link"
	storersession "yumedisk/server/internal/storer/session"
)

type ExportID string

const (
	ExportIDRW ExportID = "rw"
	ExportIDRO ExportID = "ro"
)

type Export struct {
	id       ExportID
	material auth.Material
	storage  *storage.Backend
	metadata session.Metadata
	sessions *storersession.Service
}

func newExport(id ExportID, material auth.Material, storage *storage.Backend, backendID [16]byte) *Export {
	readOnly := id == ExportIDRO
	metadata := session.Metadata{
		DiskID:        material.DiskID,
		DiskSizeBytes: storage.Size(),
		ReadOnly:      readOnly,
		BackendID:     backendID,
	}
	newManager := session.NewExclusiveManager
	if readOnly {
		newManager = session.NewSharedManager
	}
	return &Export{
		id: id, material: material, storage: storage, metadata: metadata,
		sessions: storersession.NewService(newManager(), storage, metadata),
	}
}

func (e *Export) ID() ExportID {
	return e.id
}

func (e *Export) DiskID() string {
	return e.metadata.DiskID
}

func (e *Export) ReadOnly() bool {
	return e.metadata.ReadOnly
}

func (e *Export) Metadata() session.Metadata {
	return e.metadata
}

func (e *Export) SessionService() *storersession.Service {
	return e.sessions
}

func (e *Export) RouteEntry(routeTarget string, connectionID uint64) route.Entry {
	return route.Entry{
		DiskID:       e.metadata.DiskID,
		AuthVerifier: e.material.AuthVerifier,
		RouteTarget:  routeTarget,
		ConnectionID: connectionID,
	}
}

func (e *Export) GatewayRegisterInfo(gatewayToken string) gatewaylink.RegisterInfo {
	return gatewaylink.RegisterInfo{
		GatewayToken: gatewayToken,
		DiskID:       e.metadata.DiskID,
		AuthVerifier: e.material.AuthVerifier,
	}
}
