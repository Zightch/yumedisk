package storer

import (
	"testing"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/config"
)

func newTestClaimCode(t testing.TB) string {
	t.Helper()
	claim, err := auth.GenerateClaimCode(config.DefaultClaimSecretLen)
	if err != nil {
		t.Fatal(err)
	}
	return claim
}

func newCoreFromConfig(t testing.TB, cfg config.StorerConfig) (*Core, error) {
	t.Helper()
	prepared, err := backend.Prepare(cfg)
	if err != nil {
		return nil, err
	}
	return NewCore(prepared, CoreConfig{
		ClaimCodeRW: cfg.ClaimCodeRW,
		ClaimCodeRO: cfg.ClaimCodeRO,
	})
}
