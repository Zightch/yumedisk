package storer

import (
	"context"
	"errors"
	"net"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/backend"
	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/storage"
)

func newWholeRoleWithPrepared(t *testing.T, cfg config.StorerConfig, prepared *backend.Prepared) *RoleRuntime {
	t.Helper()
	serverTLS, err := bootstrap.NewServerTLSRuntimeForTest(storerTestTLSBundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	runtime, err := newRoleRuntimeWithPrepared(cfg, prepared, serverTLS, nil)
	if err != nil {
		t.Fatalf("new role runtime from prepared: %v", err)
	}
	return runtime
}

func TestNewRoleRuntimeBackendFailureHasNoNetworkSideEffects(t *testing.T) {
	base := t.TempDir()
	missing := filepath.Join(base, "missing.raw")
	occupied, occupiedAddr := listenOccupied(t)
	defer occupied.Close()
	claim := newTestClaimCode(t)

	_, err := NewRoleRuntimeWithTLS(config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: missing,
		ClaimCodeRW:     claim,
		Whole:           config.StorerWholeConfig{ListenAddr: occupiedAddr},
	}, nil, nil)
	if err == nil {
		t.Fatal("missing storage file must fail backend preparation")
	}
	if _, statErr := os.Stat(missing); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatalf("missing storage file was created: %v", statErr)
	}
}

func TestNewRoleRuntimeTLSFailureReleasesPreparedBackend(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	_, err := NewRoleRuntime(config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: path,
		ClaimCodeRW:     newTestClaimCode(t),
		Whole: config.StorerWholeConfig{
			ListenAddr:      reserveLocalAddr(t),
			TLSCertFilePath: filepath.Join(base, "missing.crt"),
			TLSKeyFilePath:  filepath.Join(base, "missing.key"),
		},
	})
	if err == nil {
		t.Fatal("missing TLS files must fail")
	}
	if err := os.Remove(path); err != nil {
		t.Fatalf("prepared file was not released after TLS failure: %v", err)
	}
}

func TestRoleRuntimeRunListenFailureReleasesBackendAndPort(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	occupied, occupiedAddr := listenOccupied(t)
	defer occupied.Close()
	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: path,
		ClaimCodeRW:     newTestClaimCode(t),
		Whole:           config.StorerWholeConfig{ListenAddr: occupiedAddr},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}
	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new role runtime: %v", err)
	}
	runErr := runtime.Run(context.Background())
	if runErr == nil {
		t.Fatal("listen failure must return an error")
	}
	if err := os.Remove(path); err != nil {
		t.Fatalf("backend file was not released after listen failure: %v", err)
	}
}

func TestRoleRuntimeFactoryFailureReleasesPreparedBackend(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	oldFactory := newWholeRuntime
	newWholeRuntime = func(config.StorerConfig, *Core, *bootstrap.ServerTLSRuntime) (Runtime, error) {
		return nil, errors.New("injected runtime creation failure")
	}
	defer func() { newWholeRuntime = oldFactory }()

	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: path,
		ClaimCodeRW:     newTestClaimCode(t),
		Whole:           config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
	}
	serverTLS, err := bootstrap.NewServerTLSRuntimeForTest(storerTestTLSBundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	_, err = NewRoleRuntimeWithTLS(cfg, serverTLS, nil)
	if err == nil {
		t.Fatal("runtime creation failure must be returned")
	}
	if !containsText(err.Error(), "injected runtime creation failure") {
		t.Fatalf("unexpected runtime creation error: %v", err)
	}
	if err := os.Remove(path); err != nil {
		t.Fatalf("prepared backend not released after runtime factory failure: %v", err)
	}
}

func TestRoleRuntimeRegisterFailureReleasesBackendAndStopsLinks(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	gatewayAddr := reserveLocalAddr(t)
	listener := mustListenTCP(t, gatewayAddr)
	defer listener.Close()
	cfg := config.StorerConfig{
		Role:            config.StorerRoleStorer,
		StorageFilePath: path,
		ClaimCodeRW:     newTestClaimCode(t),
		Whole:           config.StorerWholeConfig{ListenAddr: config.DefaultWholeListenAddr},
		Storer: config.StorerRemoteConfig{
			GatewayAddr:  gatewayAddr,
			GatewayToken: "gateway-token",
		},
	}
	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new storer role runtime: %v", err)
	}
	setStorerRuntimeLogger(runtime, func(string, ...any) {})

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- runtime.Run(ctx) }()

	conn, err := listener.Accept()
	if err != nil {
		t.Fatalf("accept: %v", err)
	}
	secure := acceptTestGatewayTLS(t, conn)
	request := mustReadFrame(t, secure)
	header := mustParseHeader(t, request)
	if header.OpCode != proto.OpStorerRegister {
		t.Fatalf("unexpected register opcode %d", header.OpCode)
	}
	if err := frame.WriteFrame(secure, proto.BuildErrorResponse(header, proto.StatusAuthFailed)); err != nil {
		t.Fatal(err)
	}
	_ = secure.Close()
	_ = conn.Close()

	select {
	case err := <-done:
		if !errors.Is(err, ErrStorerBootstrapFatal) {
			t.Fatalf("register failure error = %v, want ErrStorerBootstrapFatal", err)
		}
	case <-time.After(4 * time.Second):
		t.Fatal("runtime did not stop after registration failure")
	}
	if err := os.Remove(path); err != nil {
		t.Fatalf("backend file was not released after registration failure: %v", err)
	}
}

func TestRoleRuntimeShutdownWaitsForInflightCallbackAndReleasesOnce(t *testing.T) {
	provider := newBlockingReadByteIO(4096)
	var closes atomic.Int32
	prepared, err := backend.NewPrepared(
		storage.NewByteIOAccess(provider, false),
		backend.Info{Format: "injected", Source: "plugin", Path: "injected"},
		provider.Flush,
		func() error {
			closes.Add(1)
			return nil
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	claimCode := newTestClaimCode(t)
	material, err := auth.ParseClaimCode(claimCode)
	if err != nil {
		t.Fatal(err)
	}
	addr := reserveLocalAddr(t)
	cfg := config.StorerConfig{
		Role:        config.StorerRoleWhole,
		ClaimCodeRW: claimCode,
		Whole:       config.StorerWholeConfig{ListenAddr: addr},
		Storer:      config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}
	runtime := newWholeRoleWithPrepared(t, cfg, prepared)

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- runtime.Run(ctx) }()
	waitForTCP(t, addr)

	conn, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatalf("dial whole: %v", err)
	}
	defer conn.Close()
	conn = mustHello(t, conn)
	requestID := uint64(1)
	authID := authenticateConnection(t, conn, material, &requestID)
	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status = %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	requestID++
	resumeTestSession(t, conn, sessionID, &requestID)

	readRequest := buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(0, 4))
	if err := frame.WriteFrame(conn, readRequest); err != nil {
		t.Fatal(err)
	}
	select {
	case <-provider.readStarted:
	case <-time.After(2 * time.Second):
		t.Fatal("read callback did not start")
	}

	cancel()
	select {
	case err := <-done:
		t.Fatalf("shutdown returned while callback was still blocked: %v", err)
	case <-time.After(100 * time.Millisecond):
	}
	if closes.Load() != 0 {
		t.Fatalf("backend released while callback blocked: closes=%d", closes.Load())
	}

	close(provider.readRelease)
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("shutdown error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("shutdown did not finish after callback released")
	}
	if closes.Load() != 1 {
		t.Fatalf("backend closes = %d, want 1", closes.Load())
	}
	_ = runtime.Close()
	if closes.Load() != 1 {
		t.Fatalf("repeated close released backend again: %d", closes.Load())
	}
	if listener, err := net.Listen("tcp", addr); err == nil {
		_ = listener.Close()
	} else {
		t.Fatalf("port was not released after shutdown: %v", err)
	}
}

func TestRoleRuntimeRunPropagatesSyncCloseFailure(t *testing.T) {
	var closes atomic.Int32
	prepared, err := backend.NewPrepared(
		storage.NewMemoryAccess(make([]byte, 64), false),
		backend.Info{Format: "ram", Source: backend.SourceRAM, Path: "ram:test"},
		func() error { return errors.New("injected shutdown sync failure") },
		func() error {
			closes.Add(1)
			return nil
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	addr := reserveLocalAddr(t)
	cfg := config.StorerConfig{
		Role:        config.StorerRoleWhole,
		ClaimCodeRW: newTestClaimCode(t),
		Whole:       config.StorerWholeConfig{ListenAddr: addr},
	}
	runtime := newWholeRoleWithPrepared(t, cfg, prepared)
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- runtime.Run(ctx) }()
	waitForTCP(t, addr)
	cancel()
	select {
	case err := <-done:
		if err == nil || err.Error() == "" ||
			!containsText(err.Error(), "injected shutdown sync failure") {
			t.Fatalf("shutdown sync failure not observable: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("runtime did not stop")
	}
	if closes.Load() != 1 {
		t.Fatalf("closes = %d, want 1", closes.Load())
	}
	if listener, err := net.Listen("tcp", addr); err == nil {
		_ = listener.Close()
	} else {
		t.Fatalf("port was not released: %v", err)
	}
}

func containsText(text, needle string) bool {
	for index := 0; index+len(needle) <= len(text); index++ {
		if text[index:index+len(needle)] == needle {
			return true
		}
	}
	return false
}

func listenOccupied(t *testing.T) (net.Listener, string) {
	t.Helper()
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	return listener, listener.Addr().String()
}

type blockingReadByteIO struct {
	size        uint64
	readStarted chan struct{}
	readRelease chan struct{}
	startOnce   sync.Once
	data        []byte
	mu          sync.Mutex
}

func newBlockingReadByteIO(size uint64) *blockingReadByteIO {
	return &blockingReadByteIO{
		size:        size,
		readStarted: make(chan struct{}),
		readRelease: make(chan struct{}),
		data:        make([]byte, size),
	}
}

func (b *blockingReadByteIO) SizeBytes() uint64 { return b.size }
func (b *blockingReadByteIO) ReadAt(offset uint64, dst []byte) error {
	b.startOnce.Do(func() { close(b.readStarted) })
	<-b.readRelease
	b.mu.Lock()
	copy(dst, b.data[offset:offset+uint64(len(dst))])
	b.mu.Unlock()
	return nil
}
func (b *blockingReadByteIO) WriteAt(offset uint64, src []byte) error {
	b.mu.Lock()
	copy(b.data[offset:offset+uint64(len(src))], src)
	b.mu.Unlock()
	return nil
}
func (b *blockingReadByteIO) FillRange(offset, length uint64, value byte) error {
	b.mu.Lock()
	for i := uint64(0); i < length; i++ {
		b.data[offset+i] = value
	}
	b.mu.Unlock()
	return nil
}
func (b *blockingReadByteIO) Flush() error { return nil }

var _ = atomic.Int32{}
