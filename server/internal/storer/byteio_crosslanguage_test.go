//go:build (linux && (amd64 || arm64)) || (windows && amd64)

package storer

import (
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"
	"unsafe"

	"github.com/ebitengine/purego"

	"yumedisk/byteio"
	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/imgplugin"
	serversession "yumedisk/server/internal/session"
	"yumedisk/server/internal/storage"
)

const (
	providerFlagReadOnly   = 1 << 0
	providerFlagFailRead   = 1 << 1
	providerFlagFailWrite  = 1 << 2
	providerFlagFailFill   = 1 << 3
	providerFlagFailFlush  = 1 << 4
	providerFlagShortRead  = 1 << 5
	providerFlagShortWrite = 1 << 6
	providerFlagGCStress   = 1 << 7
)

type byteIOProvider struct {
	name    string
	path    string
	create  func(uint64, uint32) uintptr
	destroy func(uintptr)
	handle  uintptr
}

var (
	providersOnce sync.Once
	providersSet  []*byteIOProvider
	providersErr  error
)

func loadByteIOProviders(t *testing.T) []*byteIOProvider {
	t.Helper()
	providersOnce.Do(func() {
		providersSet, providersErr = buildAndLoadByteIOProviders()
	})
	if providersErr != nil {
		t.Fatalf("byteio providers unavailable: %v", providersErr)
	}
	if len(providersSet) != 3 {
		t.Fatalf("expected 3 byteio providers, got %d", len(providersSet))
	}
	return providersSet
}

func buildAndLoadByteIOProviders() ([]*byteIOProvider, error) {
	root := locateRepoRootNoTest()
	testsDir := filepath.Join(root, "byteio", "tests")
	outDir := filepath.Join(testsDir, "out")
	if err := os.MkdirAll(outDir, 0o755); err != nil {
		return nil, err
	}
	libExt := "so"
	if runtime.GOOS == "windows" {
		libExt = "dll"
	}

	cProvider := filepath.Join(outDir, "provider_c."+libExt)
	if output, err := runBuildCommand(root, "gcc",
		"-std=c11", "-Wall", "-Wextra", "-Werror",
		"-I", filepath.Join(root, "byteio", "include"),
		"-shared", "-fPIC", "-o", cProvider,
		filepath.Join(testsDir, "providers", "c", "provider.c"),
	); err != nil {
		return nil, fmt.Errorf("build C provider: %w\n%s", err, output)
	}

	rustProvider := filepath.Join(outDir, "provider_rust."+libExt)
	rustTarget := filepath.Join(testsDir, "providers", "rust", "target")
	env := append(os.Environ(), "CARGO_TARGET_DIR="+rustTarget)
	if output, err := runBuildCommandWithEnv(root, env, "cargo",
		"build", "--offline",
		"--manifest-path", filepath.Join(testsDir, "providers", "rust", "Cargo.toml"),
	); err != nil {
		return nil, fmt.Errorf("build Rust provider: %w\n%s", err, output)
	}
	rustBuilt := filepath.Join(rustTarget, "debug", "byteio_test_provider."+libExt)
	if runtime.GOOS != "windows" {
		rustBuilt = filepath.Join(rustTarget, "debug", "libbyteio_test_provider.so")
	}
	if err := copyFileForProvider(rustBuilt, rustProvider); err != nil {
		return nil, fmt.Errorf("copy Rust provider: %w", err)
	}

	goProvider := filepath.Join(outDir, "provider_go."+libExt)
	goEnv := append(os.Environ(), "CGO_ENABLED=1")
	if output, err := runBuildCommandWithEnv(
		filepath.Join(testsDir, "providers", "go"),
		goEnv,
		"go", "build", "-buildmode=c-shared", "-o", goProvider, ".",
	); err != nil {
		return nil, fmt.Errorf("build Go provider: %w\n%s", err, output)
	}

	paths := []struct {
		name string
		path string
	}{
		{"C", cProvider},
		{"Rust", rustProvider},
		{"Go", goProvider},
	}
	providers := make([]*byteIOProvider, 0, len(paths))
	for _, item := range paths {
		provider, err := loadByteIOProvider(item.name, item.path)
		if err != nil {
			return nil, err
		}
		providers = append(providers, provider)
	}
	return providers, nil
}

func runBuildCommand(directory, name string, args ...string) (string, error) {
	return runBuildCommandWithEnv(directory, os.Environ(), name, args...)
}

func runBuildCommandWithEnv(directory string, env []string, name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.Dir = directory
	cmd.Env = env
	output, err := cmd.CombinedOutput()
	return string(output), err
}

func copyFileForProvider(source, destination string) error {
	data, err := os.ReadFile(source)
	if err != nil {
		return err
	}
	return os.WriteFile(destination, data, 0o644)
}

func loadByteIOProvider(name, path string) (*byteIOProvider, error) {
	handle, createAddr, destroyAddr, err := openProviderLibrary(path)
	if err != nil {
		return nil, err
	}
	var create func(uint64, uint32) uintptr
	var destroy func(uintptr)
	purego.RegisterFunc(&create, createAddr)
	purego.RegisterFunc(&destroy, destroyAddr)
	return &byteIOProvider{
		name:    name,
		path:    path,
		create:  create,
		destroy: destroy,
		handle:  handle,
	}, nil
}

type injectedProvider struct {
	provider  *byteIOProvider
	pointer   uintptr
	destroys  atomic.Int32
	destroyMu sync.Mutex
}

func newInjectedProviderCore(t *testing.T, provider *byteIOProvider, size uint64, flags uint32, accessReadOnly bool, withRO bool) (*Core, *injectedProvider) {
	t.Helper()
	pointer := provider.create(size, flags)
	if pointer == 0 {
		t.Fatalf("%s provider create failed", provider.name)
	}
	ioView, err := byteio.FromC(unsafe.Pointer(pointer))
	if err != nil {
		provider.destroy(pointer)
		t.Fatalf("%s FromC: %v", provider.name, err)
	}
	tracker := &injectedProvider{provider: provider, pointer: pointer}
	access := storage.NewByteIOAccess(ioView, accessReadOnly)
	prepared, err := backend.NewPrepared(access, backend.Info{
		Format:     "injected-" + provider.name,
		Source:     imgplugin.FormatSourcePlugin,
		Path:       "injected:" + provider.name,
		PluginFile: provider.path,
	}, ioView.Flush, func() error {
		tracker.destroyMu.Lock()
		defer tracker.destroyMu.Unlock()
		if tracker.destroys.Add(1) == 1 {
			provider.destroy(pointer)
		}
		return nil
	})
	if err != nil {
		provider.destroy(pointer)
		t.Fatalf("%s NewPrepared: %v", provider.name, err)
	}
	claimRW := newTestClaimCode(t)
	claimRO := ""
	if withRO {
		claimRO = newTestClaimCode(t)
	}
	core, err := NewCore(prepared, CoreConfig{ClaimCodeRW: claimRW, ClaimCodeRO: claimRO})
	if err != nil {
		_ = prepared.Close()
		t.Fatalf("%s NewCore: %v", provider.name, err)
	}
	return core, tracker
}

func openSessionForTest(t *testing.T, export *Export, connectionID uint64) uint64 {
	t.Helper()
	record, err := export.SessionService().Open(connectionID)
	if err != nil {
		t.Fatalf("open session: %v", err)
	}
	if err := export.SessionService().Resume(record.ID); err != nil {
		t.Fatalf("resume session: %v", err)
	}
	return record.ID
}

func writeTestSession(t *testing.T, export *Export, sessionID, offset uint64, data []byte) error {
	t.Helper()
	op, err := export.SessionService().BeginIO(sessionID, false)
	if err != nil {
		return err
	}
	defer op.Release()
	return op.Write(context.Background(), offset, data)
}

func readTestSession(t *testing.T, export *Export, sessionID, offset uint64, length uint32) ([]byte, error) {
	t.Helper()
	op, err := export.SessionService().BeginIO(sessionID, false)
	if err != nil {
		return nil, err
	}
	defer op.Release()
	return op.Read(context.Background(), offset, length)
}

func TestStorerAcceptsC_Rust_GoByteIOProviders(t *testing.T) {
	providers := loadByteIOProviders(t)
	for _, provider := range providers {
		provider := provider
		t.Run(provider.name, func(t *testing.T) {
			t.Run("normal-first-last-read-write-notification", func(t *testing.T) {
				core, tracker := newInjectedProviderCore(t, provider, 4096, providerFlagGCStress, false, true)
				t.Cleanup(func() { _ = core.Close() })
				rw, ok := core.Export(ExportIDRW)
				if !ok {
					t.Fatal("missing rw export")
				}
				ro, ok := core.Export(ExportIDRO)
				if !ok {
					t.Fatal("missing ro export")
				}
				rwSession := openSessionForTest(t, rw, 1)
				roSession := openSessionForTest(t, ro, 2)

				notices := make(chan uint64, 4)
				core.SetDataChangedNotifier(notifierFunc(func(id uint64) { notices <- id }))

				if err := writeTestSession(t, rw, rwSession, 0, []byte("HEAD")); err != nil {
					t.Fatalf("head write: %v", err)
				}
				if err := writeTestSession(t, rw, rwSession, 4092, []byte("TAIL")); err != nil {
					t.Fatalf("tail write: %v", err)
				}
				head, err := readTestSession(t, rw, rwSession, 0, 4)
				if err != nil || string(head) != "HEAD" {
					t.Fatalf("head read = %q %v", head, err)
				}
				tail, err := readTestSession(t, ro, roSession, 4092, 4)
				if err != nil || string(tail) != "TAIL" {
					t.Fatalf("ro tail read = %q %v", tail, err)
				}
				select {
				case id := <-notices:
					if id != roSession {
						t.Fatalf("data changed id = %d, want %d", id, roSession)
					}
				case <-time.After(time.Second):
					t.Fatal("missing data changed notification")
				}

				if _, err := readTestSession(t, rw, rwSession, 4094, 4); !errors.Is(err, serversession.ErrOutOfRange) {
					t.Fatalf("out-of-range read error = %v", err)
				}
				if err := writeTestSession(t, rw, rwSession, 4095, []byte("XY")); !errors.Is(err, serversession.ErrOutOfRange) {
					t.Fatalf("out-of-range write error = %v", err)
				}
				if err := writeTestSession(t, ro, roSession, 0, []byte("NO")); !errors.Is(err, serversession.ErrReadOnly) {
					t.Fatalf("ro export write error = %v", err)
				}

				ctx, cancel := context.WithCancel(context.Background())
				cancel()
				op, err := rw.SessionService().BeginIO(rwSession, false)
				if err != nil {
					t.Fatal(err)
				}
				if _, err := op.Read(ctx, 0, 4); !errors.Is(err, context.Canceled) {
					op.Release()
					t.Fatalf("canceled read error = %v", err)
				}
				op.Release()
				op, err = rw.SessionService().BeginIO(rwSession, false)
				if err != nil {
					t.Fatal(err)
				}
				if err := op.Write(ctx, 0, []byte("CANC")); !errors.Is(err, context.Canceled) {
					op.Release()
					t.Fatalf("canceled write error = %v", err)
				}
				op.Release()

				if err := core.Close(); err != nil {
					t.Fatalf("close core: %v", err)
				}
				if tracker.destroys.Load() != 1 {
					t.Fatalf("provider destroys = %d, want 1", tracker.destroys.Load())
				}
				if err := core.Close(); err != nil {
					t.Fatalf("second close: %v", err)
				}
				if tracker.destroys.Load() != 1 {
					t.Fatalf("provider destroyed twice")
				}
			})

			failureCases := []struct {
				name  string
				flags uint32
				op    string
				want  error
			}{
				{"fail-read", providerFlagFailRead, "read", serversession.ErrIOFailed},
				{"short-read", providerFlagShortRead, "read", serversession.ErrIOFailed},
				{"fail-write", providerFlagFailWrite, "write", serversession.ErrIOFailed},
				{"short-write", providerFlagShortWrite, "write", serversession.ErrIOFailed},
				{"provider-readonly", providerFlagReadOnly, "write", serversession.ErrReadOnly},
			}
			for _, tc := range failureCases {
				tc := tc
				t.Run(tc.name, func(t *testing.T) {
					core, tracker := newInjectedProviderCore(t, provider, 4096, tc.flags, false, false)
					rw, _ := core.Export(ExportIDRW)
					sessionID := openSessionForTest(t, rw, 1)
					var err error
					if tc.op == "read" {
						_, err = readTestSession(t, rw, sessionID, 0, 4)
					} else {
						err = writeTestSession(t, rw, sessionID, 0, []byte("DATA"))
					}
					if !errors.Is(err, tc.want) {
						t.Fatalf("%s error = %v, want %v", tc.name, err, tc.want)
					}
					if closeErr := core.Close(); closeErr != nil {
						t.Fatalf("close: %v", closeErr)
					}
					if tracker.destroys.Load() != 1 {
						t.Fatalf("destroys = %d", tracker.destroys.Load())
					}
				})
			}

			t.Run("access-readonly-rejects-without-write", func(t *testing.T) {
				core, tracker := newInjectedProviderCore(t, provider, 4096, 0, true, false)
				rw, _ := core.Export(ExportIDRW)
				sessionID := openSessionForTest(t, rw, 1)
				if err := writeTestSession(t, rw, sessionID, 0, []byte("NO")); !errors.Is(err, serversession.ErrReadOnly) {
					t.Fatalf("access readonly write error = %v", err)
				}
				if _, err := readTestSession(t, rw, sessionID, 0, 4); err != nil {
					t.Fatalf("access readonly read: %v", err)
				}
				if err := core.Close(); err != nil {
					t.Fatal(err)
				}
				if tracker.destroys.Load() != 1 {
					t.Fatalf("destroys = %d", tracker.destroys.Load())
				}
			})

			t.Run("sync-failure-observable-and-destroyed", func(t *testing.T) {
				core, tracker := newInjectedProviderCore(t, provider, 4096, providerFlagFailFlush, false, false)
				rw, _ := core.Export(ExportIDRW)
				sessionID := openSessionForTest(t, rw, 1)
				if err := writeTestSession(t, rw, sessionID, 0, []byte("SYNC")); err != nil {
					t.Fatal(err)
				}
				if err := core.Close(); err == nil {
					t.Fatal("close must report provider flush failure")
				}
				if tracker.destroys.Load() != 1 {
					t.Fatalf("destroys = %d, want 1", tracker.destroys.Load())
				}
				if err := core.Close(); err == nil {
					t.Fatal("cached close error must remain observable")
				}
				if tracker.destroys.Load() != 1 {
					t.Fatal("provider destroyed twice after failed sync")
				}
			})

			t.Run("concurrent-close", func(t *testing.T) {
				core, tracker := newInjectedProviderCore(t, provider, 4096, 0, false, false)
				rw, _ := core.Export(ExportIDRW)
				sessionID := openSessionForTest(t, rw, 1)
				stop := make(chan struct{})
				var wg sync.WaitGroup
				for worker := 0; worker < 4; worker++ {
					worker := worker
					wg.Add(1)
					go func() {
						defer wg.Done()
						for {
							select {
							case <-stop:
								return
							default:
							}
							op, err := rw.SessionService().BeginIO(sessionID, false)
							if err != nil {
								time.Sleep(time.Millisecond)
								continue
							}
							if worker%2 == 0 {
								_ = op.Write(context.Background(), uint64(worker*8), []byte("CONC"))
							} else {
								_, _ = op.Read(context.Background(), uint64(worker*8), 4)
							}
							op.Release()
						}
					}()
				}
				time.Sleep(10 * time.Millisecond)
				if err := core.Close(); err != nil {
					t.Fatalf("concurrent close error: %v", err)
				}
				close(stop)
				wg.Wait()
				if tracker.destroys.Load() != 1 {
					t.Fatalf("destroys = %d, want 1", tracker.destroys.Load())
				}
			})
		})
	}
}

type notifierFunc func(uint64)

func (f notifierFunc) NotifySessionDataChanged(id uint64) { f(id) }

func newInjectedMemoryCore(t *testing.T, readOnly bool) (*Core, []byte) {
	t.Helper()
	region := make([]byte, 4096)
	prepared, err := backend.NewPrepared(
		storage.NewMemoryAccess(region, readOnly),
		backend.Info{Format: "ram", Source: backend.SourceRAM, Path: "ram:test"},
		nil,
		nil,
	)
	if err != nil {
		t.Fatal(err)
	}
	core, err := NewCore(prepared, CoreConfig{
		ClaimCodeRW: newTestClaimCode(t),
		ClaimCodeRO: newTestClaimCode(t),
	})
	if err != nil {
		_ = prepared.Close()
		t.Fatal(err)
	}
	return core, region
}

func TestStorerAcceptsDirectMemoryAccess(t *testing.T) {
	core, region := newInjectedMemoryCore(t, false)
	rw, _ := core.Export(ExportIDRW)
	ro, _ := core.Export(ExportIDRO)
	rwSession := openSessionForTest(t, rw, 1)
	roSession := openSessionForTest(t, ro, 2)
	notices := make(chan uint64, 2)
	core.SetDataChangedNotifier(notifierFunc(func(id uint64) { notices <- id }))

	if err := writeTestSession(t, rw, rwSession, 0, []byte("HEAD")); err != nil {
		t.Fatal(err)
	}
	if err := writeTestSession(t, rw, rwSession, 4092, []byte("TAIL")); err != nil {
		t.Fatal(err)
	}
	if string(region[:4]) != "HEAD" || string(region[4092:]) != "TAIL" {
		t.Fatalf("direct region not updated: %q %q", region[:4], region[4092:])
	}
	if got, err := readTestSession(t, ro, roSession, 4092, 4); err != nil || string(got) != "TAIL" {
		t.Fatalf("tail read = %q %v", got, err)
	}
	select {
	case id := <-notices:
		if id != roSession {
			t.Fatalf("notification id = %d", id)
		}
	case <-time.After(time.Second):
		t.Fatal("missing memory notification")
	}
	if _, err := readTestSession(t, rw, rwSession, 4094, 4); !errors.Is(err, serversession.ErrOutOfRange) {
		t.Fatalf("out-of-range = %v", err)
	}
	if err := writeTestSession(t, ro, roSession, 0, []byte("NO")); !errors.Is(err, serversession.ErrReadOnly) {
		t.Fatalf("ro write = %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	op, err := rw.SessionService().BeginIO(rwSession, false)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := op.Read(ctx, 0, 4); !errors.Is(err, context.Canceled) {
		op.Release()
		t.Fatalf("canceled memory read = %v", err)
	}
	op.Release()
	if err := core.Close(); err != nil {
		t.Fatal(err)
	}
	if _, ok := core.Export(ExportIDRW); !ok {
		t.Fatal("export vanished")
	}

	readOnlyCore, readOnlyRegion := newInjectedMemoryCore(t, true)
	if len(readOnlyRegion) != 4096 {
		t.Fatal("region size mismatch")
	}
	readOnlyRW, _ := readOnlyCore.Export(ExportIDRW)
	readOnlySession := openSessionForTest(t, readOnlyRW, 1)
	if err := writeTestSession(t, readOnlyRW, readOnlySession, 0, []byte("X")); !errors.Is(err, serversession.ErrReadOnly) {
		t.Fatalf("read-only memory write = %v", err)
	}
	if err := readOnlyCore.Close(); err != nil {
		t.Fatal(err)
	}
}
