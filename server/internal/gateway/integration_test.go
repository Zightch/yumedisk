package gateway

import (
	"bytes"
	"context"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/bootstrap"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
	"yumedisk/server/internal/sessionio/writer"
	"yumedisk/server/internal/storer"
)

func TestGatewayAndStorerMinimalClosure(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	claimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	material, err := auth.ParseClaimCode(claimCode)
	if err != nil {
		t.Fatalf("parse claim code: %v", err)
	}

	clientAddr := reserveGatewayAddr(t)
	storerListenAddr := reserveGatewayAddr(t)
	gatewayToken := "dev-gateway-token"

	gatewayRuntime, storerTLS, err := newGatewayRuntimeForIntegration(t, config.GatewayConfig{
		Client: config.GatewayClientConfig{ListenAddr: clientAddr},
		Storer: config.GatewayStorerConfig{
			ListenAddr:   storerListenAddr,
			GatewayToken: gatewayToken,
		},
	})
	if err != nil {
		t.Fatalf("new gateway runtime: %v", err)
	}

	storerRuntime, err := storer.NewRoleRuntimeWithTLS(config.StorerConfig{
		Role:            config.StorerRoleStorer,
		StorageFilePath: rawPath,
		ClaimCodeRW:     claimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: config.DefaultWholeListenAddr},
		Storer: config.StorerRemoteConfig{
			GatewayAddr:  storerListenAddr,
			GatewayToken: gatewayToken,
			TLSEnabled:   true,
		},
	}, nil, storerTLS)
	if err != nil {
		t.Fatalf("new storer runtime: %v", err)
	}
	t.Cleanup(func() { _ = storerRuntime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	gatewayDone := make(chan error, 1)
	go func() {
		gatewayDone <- gatewayRuntime.Run(ctx)
	}()
	waitForGatewayAddr(t, clientAddr)
	waitForGatewayAddr(t, storerListenAddr)

	storerDone := make(chan error, 1)
	go func() {
		storerDone <- storerRuntime.Run(ctx)
	}()
	waitForRoute(t, gatewayRuntime, material.DiskID)
	conn, err := net.Dial("tcp", clientAddr)
	if err != nil {
		t.Fatalf("dial gateway: %v", err)
	}
	defer conn.Close()
	conn = mustGatewayHello(t, conn)

	requestID := uint64(1)
	authID := authenticateGatewayConnection(t, conn, material, &requestID)

	openHeader := mustGatewayHeader(t, openGatewaySession(t, conn, requestID, authID))
	sessionID := openHeader.SessionID
	if sessionID == 0 {
		t.Fatal("expected non-zero gateway session id")
	}
	requestID++
	resumeGatewaySession(t, conn, sessionID, &requestID)

	describeResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpSessionDescribe, requestID, sessionID, nil))
	describeHeader := mustGatewayHeader(t, describeResp)
	if describeHeader.StatusCode != proto.StatusOK {
		t.Fatalf("describe status: %d", describeHeader.StatusCode)
	}
	diskSize, readOnly, _, err := proto.ParseSessionDescribeResponseBody(describeResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse describe response: %v", err)
	}
	if diskSize != 4096 || readOnly {
		t.Fatalf("unexpected describe response: size=%d readOnly=%v", diskSize, readOnly)
	}
	requestID++

	writePayload := append(proto.BuildReadWriteBody(32, 4), []byte("D123")...)
	writeResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpWriteAt, requestID, sessionID, writePayload))
	if header := mustGatewayHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("write status: %d", header.StatusCode)
	}
	requestID++

	readResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(32, 4)))
	readHeader := mustGatewayHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("read status: %d", readHeader.StatusCode)
	}
	if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody([]byte("D123"))) {
		t.Fatalf("unexpected read payload: %q", string(readResp[proto.HeaderSize:]))
	}
	requestID++

	if err := frame.WriteFrame(conn, buildGatewayNotice(
		proto.OpSessionCloseNotice,
		sessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	)); err != nil {
		t.Fatalf("write close notice: %v", err)
	}
	requestID++

	readAfterCloseResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(0, 1)))
	if header := mustGatewayHeader(t, readAfterCloseResp); header.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("read-after-close status: %d", header.StatusCode)
	}

	cancel()
	select {
	case err := <-gatewayDone:
		if err != nil {
			t.Fatalf("gateway runtime exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("gateway runtime did not stop in time")
	}
	select {
	case err := <-storerDone:
		if err != nil {
			t.Fatalf("storer runtime exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("storer runtime did not stop in time")
	}
}

func TestWholeAndGatewayClientContractParity(t *testing.T) {
	t.Parallel()

	claimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	material, err := auth.ParseClaimCode(claimCode)
	if err != nil {
		t.Fatalf("parse claim code: %v", err)
	}

	wholeRawPath := filepath.Join(t.TempDir(), "whole.raw")
	if err := os.WriteFile(wholeRawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write whole raw file: %v", err)
	}
	wholeAddr := reserveGatewayAddr(t)
	wholeTLS, err := bootstrap.NewServerTLSRuntimeForTest(gatewayIntegrationTLSBundle.ServerConfig(false), 2*time.Second)
	if err != nil {
		t.Fatalf("create whole tls runtime: %v", err)
	}
	wholeRuntime, err := storer.NewRoleRuntimeWithTLS(config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: wholeRawPath,
		ClaimCodeRW:     claimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: wholeAddr},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}, wholeTLS, nil)
	if err != nil {
		t.Fatalf("new whole runtime: %v", err)
	}
	t.Cleanup(func() { _ = wholeRuntime.Close() })

	wholeCtx, wholeCancel := context.WithCancel(t.Context())
	defer wholeCancel()
	wholeDone := make(chan error, 1)
	go func() { wholeDone <- wholeRuntime.Run(wholeCtx) }()
	waitForGatewayAddr(t, wholeAddr)
	exerciseClientContract(t, wholeAddr, material)
	wholeCancel()
	awaitRuntimeStop(t, wholeDone, "whole runtime")

	remoteRawPath := filepath.Join(t.TempDir(), "remote.raw")
	if err := os.WriteFile(remoteRawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write remote raw file: %v", err)
	}
	clientAddr := reserveGatewayAddr(t)
	storerListenAddr := reserveGatewayAddr(t)
	gatewayToken := "parity-gateway-token"
	gatewayRuntime, storerTLS, err := newGatewayRuntimeForIntegration(t, config.GatewayConfig{
		Client: config.GatewayClientConfig{ListenAddr: clientAddr},
		Storer: config.GatewayStorerConfig{
			ListenAddr:   storerListenAddr,
			GatewayToken: gatewayToken,
		},
	})
	if err != nil {
		t.Fatalf("new gateway runtime: %v", err)
	}
	remoteRuntime, err := storer.NewRoleRuntimeWithTLS(config.StorerConfig{
		Role:            config.StorerRoleStorer,
		StorageFilePath: remoteRawPath,
		ClaimCodeRW:     claimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: config.DefaultWholeListenAddr},
		Storer: config.StorerRemoteConfig{
			GatewayAddr:  storerListenAddr,
			GatewayToken: gatewayToken,
			TLSEnabled:   true,
		},
	}, nil, storerTLS)
	if err != nil {
		t.Fatalf("new remote storer runtime: %v", err)
	}
	t.Cleanup(func() { _ = remoteRuntime.Close() })

	remoteCtx, remoteCancel := context.WithCancel(t.Context())
	defer remoteCancel()
	gatewayDone := make(chan error, 1)
	remoteDone := make(chan error, 1)
	go func() { gatewayDone <- gatewayRuntime.Run(remoteCtx) }()
	waitForGatewayAddr(t, clientAddr)
	waitForGatewayAddr(t, storerListenAddr)
	go func() { remoteDone <- remoteRuntime.Run(remoteCtx) }()
	waitForRoute(t, gatewayRuntime, material.DiskID)
	exerciseClientContract(t, clientAddr, material)
	remoteCancel()
	awaitRuntimeStop(t, gatewayDone, "gateway runtime")
	awaitRuntimeStop(t, remoteDone, "remote storer runtime")
}

// Both modes must meet the contract independently. Matching error responses
// alone cannot establish successful I/O or a correct session transition.
func exerciseClientContract(t *testing.T, address string, material auth.Material) {
	t.Helper()
	conn, err := net.Dial("tcp", address)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn = mustGatewayHello(t, conn)
	_ = conn.SetDeadline(time.Now().Add(10 * time.Second))

	var requestID uint64
	exchange := func(op uint8, id uint64, body []byte, status uint16, urgent bool) []byte {
		t.Helper()
		requestID++
		resp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(op, requestID, id, body))
		h := mustGatewayHeader(t, resp)
		if h.OpCode != op || h.RequestID != requestID || h.Flags != proto.FlagResponse || h.StatusCode != status || writer.IsUrgentControlPayload(resp) != urgent {
			t.Fatalf("%s op=%d: response %+v, want status=%d urgent=%v", address, op, h, status, urgent)
		}
		if op != proto.OpSessionOpen && h.SessionID != id {
			t.Fatalf("session mismatch %+v", h)
		}
		return resp
	}

	start := exchange(proto.OpAuthStart, 0, []byte(material.DiskID), proto.StatusOK, true)
	challenge, err := proto.ParseAuthStartResponseBody(start[proto.HeaderSize:])
	if err != nil {
		t.Fatal(err)
	}
	proof := auth.ComputeProof(material.AuthVerifier, challenge.Salt[:])
	finish := exchange(proto.OpAuthFinish, 0, proto.BuildAuthFinishRequestBody(challenge.ChallengeToken, proof), proto.StatusOK, true)
	authID, err := proto.ParseAuthFinishResponseBody(finish[proto.HeaderSize:])
	if err != nil {
		t.Fatal(err)
	}
	open := exchange(proto.OpSessionOpen, 0, proto.BuildSessionOpenRequestBody(authID), proto.StatusOK, true)
	id := mustGatewayHeader(t, open).SessionID
	if id == 0 {
		t.Fatal("missing session id")
	}

	read := proto.BuildReadBody(16, 4)
	write := append(proto.BuildReadWriteBody(16, 4), []byte("SYNC")...)
	exchange(proto.OpReadAt, id, read, proto.StatusSessionPaused, false)
	exchange(proto.OpWriteAt, id, write, proto.StatusSessionPaused, false)
	versions := proto.BuildCompactVersionsBody([]uint16{0})
	ack := exchange(proto.OpCompactRenegotiate, id, versions, proto.StatusOK, true)
	selected, _, _, err := proto.ParseCompactRenegotiateResponseBody(ack[proto.HeaderSize:])
	if err != nil || selected != 0 {
		t.Fatalf("raw negotiation: %d %v", selected, err)
	}
	exchange(proto.OpSessionResume, id, nil, proto.StatusOK, true)
	describe := exchange(proto.OpSessionDescribe, id, nil, proto.StatusOK, true)
	size, ro, _, err := proto.ParseSessionDescribeResponseBody(describe[proto.HeaderSize:])
	if err != nil || size != 4096 || ro {
		t.Fatalf("describe: %d readOnly=%v err=%v", size, ro, err)
	}
	exchange(proto.OpWriteAt, id, write, proto.StatusOK, false)
	exchange(proto.OpSessionPause, id, nil, proto.StatusOK, false)
	exchange(proto.OpReadAt, id, read, proto.StatusSessionPaused, false)
	exchange(proto.OpSessionResume, id, nil, proto.StatusOK, true)
	resp := exchange(proto.OpReadAt, id, read, proto.StatusOK, false)
	if !bytes.Equal(resp[proto.HeaderSize:], []byte{proto.CompressRaw, 'S', 'Y', 'N', 'C'}) {
		t.Fatalf("read-back: %x", resp[proto.HeaderSize:])
	}
	exchange(proto.OpConnHeartbeat, 0, nil, proto.StatusOK, true)
	if err := frame.WriteFrame(conn, buildGatewayNotice(proto.OpSessionCloseNotice, id, proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose))); err != nil {
		t.Fatal(err)
	}
	exchange(proto.OpReadAt, id, read, proto.StatusSessionUnavailable, false)
}

func awaitRuntimeStop(t *testing.T, done <-chan error, name string) {
	t.Helper()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("%s exited with error: %v", name, err)
		}
	case <-time.After(3 * time.Second):
		t.Fatalf("%s did not stop in time", name)
	}
}

func TestGatewayAndStorerSupportsReadOnlyExportDataPlane(t *testing.T) {
	t.Parallel()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	rwClaimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate rw claim code: %v", err)
	}
	rwMaterial, err := auth.ParseClaimCode(rwClaimCode)
	if err != nil {
		t.Fatalf("parse rw claim code: %v", err)
	}
	roClaimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate ro claim code: %v", err)
	}
	roMaterial, err := auth.ParseClaimCode(roClaimCode)
	if err != nil {
		t.Fatalf("parse ro claim code: %v", err)
	}

	clientAddr := reserveGatewayAddr(t)
	storerListenAddr := reserveGatewayAddr(t)
	gatewayToken := "dev-gateway-token"

	gatewayRuntime, storerTLS, err := newGatewayRuntimeForIntegration(t, config.GatewayConfig{
		Client: config.GatewayClientConfig{ListenAddr: clientAddr},
		Storer: config.GatewayStorerConfig{
			ListenAddr:   storerListenAddr,
			GatewayToken: gatewayToken,
		},
	})
	if err != nil {
		t.Fatalf("new gateway runtime: %v", err)
	}

	storerRuntime, err := storer.NewRoleRuntimeWithTLS(config.StorerConfig{
		Role:            config.StorerRoleStorer,
		StorageFilePath: rawPath,
		ClaimCodeRW:     rwClaimCode,
		ClaimCodeRO:     roClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: config.DefaultWholeListenAddr},
		Storer: config.StorerRemoteConfig{
			GatewayAddr:  storerListenAddr,
			GatewayToken: gatewayToken,
			TLSEnabled:   true,
		},
	}, nil, storerTLS)
	if err != nil {
		t.Fatalf("new storer runtime: %v", err)
	}
	t.Cleanup(func() { _ = storerRuntime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	gatewayDone := make(chan error, 1)
	go func() {
		gatewayDone <- gatewayRuntime.Run(ctx)
	}()
	waitForGatewayAddr(t, clientAddr)
	waitForGatewayAddr(t, storerListenAddr)

	storerDone := make(chan error, 1)
	go func() {
		storerDone <- storerRuntime.Run(ctx)
	}()
	waitForRoute(t, gatewayRuntime, rwMaterial.DiskID)
	waitForRoute(t, gatewayRuntime, roMaterial.DiskID)
	rwConn, err := net.Dial("tcp", clientAddr)
	if err != nil {
		t.Fatalf("dial gateway rw: %v", err)
	}
	defer rwConn.Close()
	rwConn = mustGatewayHello(t, rwConn)

	rwRequestID := uint64(1)
	rwAuthID := authenticateGatewayConnection(t, rwConn, rwMaterial, &rwRequestID)

	rwOpenHeader := mustGatewayHeader(t, openGatewaySession(t, rwConn, rwRequestID, rwAuthID))
	rwSessionID := rwOpenHeader.SessionID
	rwRequestID++
	resumeGatewaySession(t, rwConn, rwSessionID, &rwRequestID)

	writePayload := append(proto.BuildReadWriteBody(0, 4), []byte("BOOT")...)
	writeResp := mustGatewayRoundTrip(t, rwConn, buildGatewayRequest(proto.OpWriteAt, rwRequestID, rwSessionID, writePayload))
	if header := mustGatewayHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("rw write status: %d", header.StatusCode)
	}
	rwRequestID++

	roConn, err := net.Dial("tcp", clientAddr)
	if err != nil {
		t.Fatalf("dial gateway ro: %v", err)
	}
	defer roConn.Close()
	roConn = mustGatewayHello(t, roConn)

	roRequestID := uint64(1)
	roAuthID := authenticateGatewayConnection(t, roConn, roMaterial, &roRequestID)

	roOpenHeader := mustGatewayHeader(t, openGatewaySession(t, roConn, roRequestID, roAuthID))
	roSessionID := roOpenHeader.SessionID
	roRequestID++
	resumeGatewaySession(t, roConn, roSessionID, &roRequestID)

	describeResp := mustGatewayRoundTrip(t, roConn, buildGatewayRequest(proto.OpSessionDescribe, roRequestID, roSessionID, nil))
	describeHeader := mustGatewayHeader(t, describeResp)
	if describeHeader.StatusCode != proto.StatusOK {
		t.Fatalf("ro describe status: %d", describeHeader.StatusCode)
	}
	diskSize, readOnly, _, err := proto.ParseSessionDescribeResponseBody(describeResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse ro describe response: %v", err)
	}
	if diskSize != 4096 || !readOnly {
		t.Fatalf("unexpected ro describe response: size=%d readOnly=%v", diskSize, readOnly)
	}
	roRequestID++

	readResp := mustGatewayRoundTrip(t, roConn, buildGatewayRequest(proto.OpReadAt, roRequestID, roSessionID, proto.BuildReadBody(0, 4)))
	readHeader := mustGatewayHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("ro read status: %d", readHeader.StatusCode)
	}
	if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody([]byte("BOOT"))) {
		t.Fatalf("unexpected ro read payload: %q", string(readResp[proto.HeaderSize:]))
	}
	roRequestID++

	writePayload = append(proto.BuildReadWriteBody(4, 4), []byte("SYNC")...)
	writeResp = mustGatewayRoundTrip(t, rwConn, buildGatewayRequest(proto.OpWriteAt, rwRequestID, rwSessionID, writePayload))
	if header := mustGatewayHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("second rw write status: %d", header.StatusCode)
	}
	rwRequestID++

	dataChangedNotice := mustGatewayReadFrame(t, roConn)
	dataChangedHeader := mustGatewayHeader(t, dataChangedNotice)
	if dataChangedHeader.Flags != proto.FlagNotice {
		t.Fatalf("expected data changed notice, got flags=%d", dataChangedHeader.Flags)
	}
	if dataChangedHeader.OpCode != proto.OpSessionDataChangedNotice {
		t.Fatalf("unexpected notice op: %d", dataChangedHeader.OpCode)
	}
	if dataChangedHeader.SessionID != roSessionID {
		t.Fatalf("unexpected notice session id: %d", dataChangedHeader.SessionID)
	}
	if len(dataChangedNotice) != proto.HeaderSize {
		t.Fatalf("unexpected data changed notice body length: %d", len(dataChangedNotice)-proto.HeaderSize)
	}

	readResp = mustGatewayRoundTrip(t, roConn, buildGatewayRequest(proto.OpReadAt, roRequestID, roSessionID, proto.BuildReadBody(4, 4)))
	readHeader = mustGatewayHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("ro read after notice status: %d", readHeader.StatusCode)
	}
	if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody([]byte("SYNC"))) {
		t.Fatalf("unexpected ro read-after-notice payload: %q", string(readResp[proto.HeaderSize:]))
	}
	roRequestID++

	roWritePayload := append(proto.BuildReadWriteBody(0, 4), []byte("FAIL")...)
	roWriteResp := mustGatewayRoundTrip(t, roConn, buildGatewayRequest(proto.OpWriteAt, roRequestID, roSessionID, roWritePayload))
	if header := mustGatewayHeader(t, roWriteResp); header.StatusCode != proto.StatusIOReadOnly {
		t.Fatalf("ro write status: %d", header.StatusCode)
	}

	cancel()
	select {
	case err := <-gatewayDone:
		if err != nil {
			t.Fatalf("gateway runtime exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("gateway runtime did not stop in time")
	}
	select {
	case err := <-storerDone:
		if err != nil {
			t.Fatalf("storer runtime exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("storer runtime did not stop in time")
	}
}

func authenticateGatewayConnection(t *testing.T, conn net.Conn, material auth.Material, requestID *uint64) uint64 {
	t.Helper()

	startResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpAuthStart, *requestID, 0, []byte(material.DiskID)))
	startHeader := mustGatewayHeader(t, startResp)
	if startHeader.StatusCode != proto.StatusOK {
		t.Fatalf("auth start status: %d", startHeader.StatusCode)
	}
	startBody, err := proto.ParseAuthStartResponseBody(startResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse auth start: %v", err)
	}

	*requestID++
	proof := auth.ComputeProof(material.AuthVerifier, startBody.Salt[:])
	finishBody := proto.BuildAuthFinishRequestBody(startBody.ChallengeToken, proof)
	finishResp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpAuthFinish, *requestID, 0, finishBody))
	finishHeader := mustGatewayHeader(t, finishResp)
	*requestID++
	if finishHeader.StatusCode == proto.StatusOK {
		authID, err := proto.ParseAuthFinishResponseBody(finishResp[proto.HeaderSize:])
		if err != nil {
			t.Fatalf("parse auth finish: %v", err)
		}
		return authID
	}
	t.Fatalf("auth finish status: %d", finishHeader.StatusCode)
	return 0
}

func waitForRoute(t *testing.T, r *Runtime, diskID string) {
	t.Helper()
	deadline := time.Now().Add(3 * time.Second)
	for {
		if _, ok := r.storerRoutes.LookupRoute(diskID); ok {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("route not published: %s", diskID)
		}
		time.Sleep(time.Millisecond)
	}
}

func openGatewaySession(t *testing.T, conn net.Conn, requestID, authID uint64) []byte {
	t.Helper()
	resp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	if h := mustGatewayHeader(t, resp); h.StatusCode != proto.StatusOK || h.SessionID == 0 {
		t.Fatalf("open: %+v", h)
	}
	return resp
}

func reserveGatewayAddr(t *testing.T) string {
	t.Helper()

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("reserve addr: %v", err)
	}
	defer listener.Close()

	tcpAddr, ok := listener.Addr().(*net.TCPAddr)
	if !ok {
		t.Fatalf("unexpected listener addr type: %T", listener.Addr())
	}
	return net.JoinHostPort("127.0.0.1", strconv.Itoa(tcpAddr.Port))
}

func waitForGatewayAddr(t *testing.T, addr string) {
	t.Helper()

	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		conn, err := net.DialTimeout("tcp", addr, 100*time.Millisecond)
		if err == nil {
			_ = conn.Close()
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatalf("addr did not start listening: %s", addr)
}

// resumeGatewaySession leaves the paused state a session opens in. The tests
// here exercise the data plane and do not renegotiate a compact version.
func resumeGatewaySession(t *testing.T, conn net.Conn, sessionID uint64, requestID *uint64) {
	t.Helper()
	resp := mustGatewayRoundTrip(t, conn, buildGatewayRequest(proto.OpSessionResume, *requestID, sessionID, nil))
	if header := mustGatewayHeader(t, resp); header.StatusCode != proto.StatusOK || header.OpCode != proto.OpSessionResume || header.Flags != proto.FlagResponse || header.RequestID != *requestID {
		t.Fatalf("expected ResumeAck: %+v", header)
	}
	*requestID++
}

func mustGatewayRoundTrip(t *testing.T, conn net.Conn, payload []byte) []byte {
	t.Helper()

	if err := frame.WriteFrame(conn, payload); err != nil {
		t.Fatalf("write frame: %v", err)
	}
	return mustGatewayReadFrame(t, conn)
}

func mustGatewayReadFrame(t *testing.T, conn net.Conn) []byte {
	t.Helper()

	buffer := make([]byte, frame.MaxPayloadSize)
	resp, err := frame.ReadFrameInto(conn, buffer)
	if err != nil {
		t.Fatalf("read frame: %v", err)
	}
	out := make([]byte, len(resp))
	copy(out, resp)
	return out
}

func mustGatewayHeader(t *testing.T, payload []byte) proto.Header {
	t.Helper()

	header, err := proto.ParseHeader(payload)
	if err != nil {
		t.Fatalf("parse header: %v", err)
	}
	return header
}

func buildGatewayRequest(opCode uint8, requestID uint64, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

func buildGatewayNotice(opCode uint8, sessionID uint64, body []byte) []byte {
	return proto.BuildNotice(opCode, sessionID, body)
}

func mustGatewayHello(t *testing.T, conn net.Conn) net.Conn {
	t.Helper()
	return connectGatewayIntegrationTLS(t, conn)
}
