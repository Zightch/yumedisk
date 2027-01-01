package link

import (
	"testing"
	"time"

	"yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
	storersession "yumedisk/server/internal/storer/session"
)

func TestLinkRuntimeSessionOwnershipFollowsOpeningConnection(t *testing.T) {
	t.Parallel()

	store, err := storage.NewStore(storage.NewMemoryAccess(make([]byte, 4096), false))
	if err != nil {
		t.Fatalf("new memory storage: %v", err)
	}
	t.Cleanup(func() { _ = store.Close() })
	sessions := storersession.NewService(session.NewSharedManager(), store, session.Metadata{
		DiskID:        "DISK000000000001",
		DiskSizeBytes: store.Size(),
		ReadOnly:      false,
	})

	owned, err := sessions.Open(17)
	if err != nil {
		t.Fatalf("open owned session: %v", err)
	}
	foreign, err := sessions.Open(18)
	if err != nil {
		t.Fatalf("open foreign session: %v", err)
	}

	runtime, err := NewLinkRuntime(
		"127.0.0.1:1",
		RegisterInfo{
			GatewayToken: "gateway-token",
			DiskID:       "DISK000000000001",
			AuthVerifier: [64]byte{1},
		},
		sessions,
		time.Second,
		false,
		nil,
	)
	if err != nil {
		t.Fatalf("new link runtime: %v", err)
	}

	if !runtime.ownsSession(17, owned.ID) {
		t.Fatalf("session %d opened on connection 17 is not owned by it", owned.ID)
	}
	if runtime.ownsSession(18, owned.ID) {
		t.Fatalf("session %d opened on connection 17 is owned by connection 18", owned.ID)
	}
	if runtime.ownsSession(17, foreign.ID) {
		t.Fatalf("session %d opened on connection 18 is owned by connection 17", foreign.ID)
	}
	if runtime.ownsSession(17, owned.ID+1000) {
		t.Fatal("unknown session id reported as owned")
	}
}
